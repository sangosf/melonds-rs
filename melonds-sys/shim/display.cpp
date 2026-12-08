// The display renderer: melonDS 1.1's OpenGL renderers (classic or
// compute, shim/v11) drawing a console's picture at a higher internal
// resolution, as the GPU's display-only shadow (GPU::SetShadowRenderer).
// As in melonDS 1.1, the 2D engines are drawn by its software 2D renderer
// in accelerated mode, the 3D scene by its OpenGL 3D renderer, and its
// compositor puts them together. The software renderer stays the
// console's own; this one only ever produces pixels for a host to show,
// so nothing chosen here can change the emulation.
//
// Each console that uses it owns an OpenGL context on a hidden window.
// The context is made current around RunFrame on whichever thread runs
// the console, and released after, so a console can move between threads
// (a rollback pair's workers, a host thread) freely. After every frame
// drawn with rendering on, both screens are read back into one RGBA8
// image, top screen on the left, as the console's display frame.

#include "instance.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#if defined(OGLRENDERER_ENABLED) && defined(_WIN32)
#define MDS_DISPLAY_GL 1
#endif

#ifdef MDS_DISPLAY_GL
#include <windows.h>

#include "v11/GPU2D_Soft.h"
#include "v11/GPU3D_Compute.h"
#include "v11/GPU3D_OpenGL.h"
#include "frontend/glad/glad_wgl.h"

using namespace melonDS;

namespace
{

// melonDS 1.1's display pipeline on the fork's GPU: each call the GPU makes
// into its shadow is the 1.1 GPU's call into its renderers at the same
// point of the frame (1.1's src/GPU.cpp).
class V11Display : public Renderer
{
public:
    V11Display(melonDS::GPU& gpu, std::unique_ptr<v11::Renderer3D>&& r3d)
        : Renderer(gpu), R3D(std::move(r3d)), Soft(gpu), UnitA(0, gpu), UnitB(1, gpu)
    {
        for (auto& buf : Out.Framebuffer)
            for (auto& fb : buf)
            {
                fb = std::make_unique<u32[]>(kFbSize);
                std::fill_n(fb.get(), kFbSize, 0xFFFFFFFF);
            }
        Soft.Current3D = R3D.get();
    }

    v11::Renderer3D& R3D_() { return *R3D; }
    const v11::Frames& Frames() const { return Out; }

    bool Init() override { return true; }
    void Reset() override { R3D->Reset(GPU); }
    void Stop() override { R3D->Stop(Out); }
    void SetRenderSettings(RendererSettings&) override {}

    void DrawScanline(u32 line) override
    {
        // 1.1's AssignFramebuffers: the engine POWCNT1 puts on top draws
        // into framebuffer 0.
        const int back = Out.FrontBuffer ^ 1;
        if (GPU.ScreenSwap)
            Soft.SetFramebuffer(Out.Framebuffer[back][0].get(), Out.Framebuffer[back][1].get());
        else
            Soft.SetFramebuffer(Out.Framebuffer[back][1].get(), Out.Framebuffer[back][0].get());
        Sync();
        Soft.DrawScanline(line, &UnitA);
        Soft.DrawScanline(line, &UnitB);
    }

    void DrawSprites(u32 line) override
    {
        Sync();
        Soft.DrawSprites(line, &UnitA);
        Soft.DrawSprites(line, &UnitB);
    }

    void Start3DRendering() override { R3D->RenderFrame(GPU); }
    void Finish3DRendering() override { R3D->VCount144(GPU); }
    void Restart3DRendering() override { R3D->RestartFrame(GPU); }

    void VBlank() override
    {
        // The frame's 2D is all drawn: put it together with the 3D.
        R3D->Blit(Out);
    }

    void VBlankEnd() override
    {
        Sync();
        Soft.VBlankEnd(&UnitA, &UnitB);
        UnitA.VBlankEnd();
        UnitB.VBlankEnd();
    }

    void AllocCapture(u32, u32, u32) override {}
    void SyncVRAMCapture(u32, u32, u32, bool) override {}

    bool GetFramebuffers(void** top, void** bottom) override
    {
        *top = nullptr;
        *bottom = nullptr;
        return false;
    }

    void SwapBuffers() override { Out.FrontBuffer ^= 1; }

    bool NeedsShaderCompile() override { return R3D->NeedsShaderCompile(); }
    void ShaderCompileStep(int& current, int& count) override { R3D->ShaderCompileStep(current, count); }

private:
    static constexpr size_t kFbSize = (256*3 + 1) * 192;

    void Sync()
    {
        UnitA.Sync(GPU.GPU2D_A);
        UnitB.Sync(GPU.GPU2D_B);
    }

    std::unique_ptr<v11::Renderer3D> R3D;
    v11::GPU2D::SoftRenderer Soft;
    v11::GPU2D::Unit UnitA, UnitB;
    v11::Frames Out;
};

}

struct MdsDisplay
{
    HWND hwnd = nullptr;
    HDC hdc = nullptr;
    HGLRC ctx = nullptr;
    // 1 classic, 2 compute.
    int kind = 0;
    int scale = 1;
    // The scale frames are read back at, 1 to `scale`; 0 is `scale`. Below
    // it, the GPU shrinks the picture first (halving, then one last
    // linear step), so only what the window shows crosses to the CPU.
    int out_scale = 0;
    // Frames come at the pace they are watched (see
    // mds_display_set_paced): at most one frame of GPU work queued.
    bool paced = true;
    // The shrinking's two work textures, used in turn.
    GLuint shrink_tex[2] = {};
    GLuint shrink_fbo[2] = {};
    uint32_t shrink_w[2] = {};
    uint32_t shrink_h[2] = {};
    V11Display* renderer = nullptr;
    GLuint fbo = 0;
    // The readback ring: each displayed frame is copied into a pixel
    // buffer without waiting for the GPU, and collected once its fence
    // says the GPU is done with it.
    static constexpr int kRing = 3;
    GLuint pbo[kRing] = {};
    GLsync fence[kRing] = {};
    uint32_t pbo_scale[kRing] = {};
    // Which settings each readback was drawn with, and whether they had
    // settled by then (see kSettle).
    uint32_t pbo_epoch[kRing] = {};
    bool pbo_settled[kRing] = {};
    int next = 0;
    // The settings' generation, and frames drawn with them so far.
    uint32_t epoch = 0;
    uint32_t drawn = 0;
    size_t pbo_size = 0;
    std::vector<uint8_t> frame;
    uint32_t width = 0;
    uint32_t height = 0;
    bool has_frame = false;
    // The caller's buffer for the next collected frame (see
    // mds_display_set_target), and what collecting left since the last
    // mds_display_take: 0 nothing, 1 in the target, 2 in `frame`.
    uint8_t* target = nullptr;
    size_t target_len = 0;
    int fresh = 0;
};

// The scale a frame is read back at.
static int out_scale_of(const MdsDisplay& d)
{
    return d.out_scale > 0 && d.out_scale < d.scale ? d.out_scale : d.scale;
}

// Frames drawn after a settings change before one is shown: the first has
// no 3D drawn with the new settings yet (the 3D scene is drawn a frame
// ahead), and new buffers and textures hold whatever was in that memory
// before (white, or an old picture) until drawn into. Until then the last
// frame shown stays, so a change never shows a half-made picture.
constexpr uint32_t kSettle = 3;

namespace
{

const wchar_t* kWindowClass = L"melonds_rs_display";

bool register_class()
{
    static bool done = false;
    if (done)
        return true;
    WNDCLASSW wc {};
    wc.style = CS_OWNDC;
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kWindowClass;
    if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        return false;
    done = true;
    return true;
}

// A hidden window with an OpenGL pixel format, and a core-profile context
// on it: 4.3 (what the compute renderer needs), else 3.2 (the classic one).
bool create_context(MdsDisplay& d)
{
    if (!register_class())
        return false;
    d.hwnd = CreateWindowExW(0, kWindowClass, L"", WS_POPUP, 0, 0, 16, 16, nullptr, nullptr,
                             GetModuleHandleW(nullptr), nullptr);
    if (!d.hwnd)
        return false;
    d.hdc = GetDC(d.hwnd);
    PIXELFORMATDESCRIPTOR pfd {};
    pfd.nSize = sizeof(pfd);
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.iLayerType = PFD_MAIN_PLANE;
    int format = ChoosePixelFormat(d.hdc, &pfd);
    if (!format || !SetPixelFormat(d.hdc, format, &pfd))
        return false;

    // A legacy context first, to load the extension that makes a core one.
    HGLRC legacy = wglCreateContext(d.hdc);
    if (!legacy || !wglMakeCurrent(d.hdc, legacy))
        return false;
    static bool wgl_loaded = false;
    if (!wgl_loaded)
        wgl_loaded = gladLoadWGL(d.hdc) != 0;
    if (wgl_loaded && GLAD_WGL_ARB_create_context)
    {
        for (int minor_major : {0x43, 0x32})
        {
            const int attribs[] = {
                WGL_CONTEXT_MAJOR_VERSION_ARB, minor_major >> 4,
                WGL_CONTEXT_MINOR_VERSION_ARB, minor_major & 0xF,
                WGL_CONTEXT_PROFILE_MASK_ARB, WGL_CONTEXT_CORE_PROFILE_BIT_ARB,
                0,
            };
            d.ctx = wglCreateContextAttribsARB(d.hdc, nullptr, attribs);
            if (d.ctx)
                break;
        }
    }
    wglMakeCurrent(nullptr, nullptr);
    wglDeleteContext(legacy);
    if (!d.ctx || !wglMakeCurrent(d.hdc, d.ctx))
        return false;
    static bool gl_loaded = false;
    if (!gl_loaded)
        gl_loaded = gladLoadGL() != 0;
    if (gl_loaded && getenv("MDS_GL_INFO"))
        fprintf(stderr, "display renderer GL: %s / %s / %s\n", (const char*)glGetString(GL_VENDOR),
                (const char*)glGetString(GL_RENDERER), (const char*)glGetString(GL_VERSION));
    wglMakeCurrent(nullptr, nullptr);
    return gl_loaded;
}

void destroy_context(MdsDisplay& d)
{
    if (d.ctx)
        wglDeleteContext(d.ctx);
    if (d.hwnd)
    {
        if (d.hdc)
            ReleaseDC(d.hwnd, d.hdc);
        DestroyWindow(d.hwnd);
    }
    d = MdsDisplay {};
}

bool current(MdsDisplay& d)
{
    return d.ctx && wglMakeCurrent(d.hdc, d.ctx);
}

void release()
{
    wglMakeCurrent(nullptr, nullptr);
}

// A finished readback, into the display frame: both screens side by
// side, top screen on the left. The compositor keeps row 0 at the top of
// the screen (1.1's frontend samples it that way), so rows are in order.
void collect(MdsDisplay& d, int slot)
{
    if (d.pbo_epoch[slot] != d.epoch || !d.pbo_settled[slot])
    {
        // Drawn with other settings, or before these settled: dropped.
        glDeleteSync(d.fence[slot]);
        d.fence[slot] = nullptr;
        return;
    }
    const uint32_t scale = d.pbo_scale[slot];
    const uint32_t sw = 256 * scale, sh = 192 * scale;
    glBindBuffer(GL_PIXEL_PACK_BUFFER, d.pbo[slot]);
    const uint8_t* src = static_cast<const uint8_t*>(
        glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, size_t(sw) * sh * 4 * 2, GL_MAP_READ_BIT));
    if (src)
    {
        d.width = sw * 2;
        d.height = sh;
        const size_t need = size_t(d.width) * d.height * 4;
        // Straight into the caller's buffer when it has one big enough
        // (one copy out of the GPU's, not two), else into our own.
        uint8_t* dst;
        if (d.target && d.target_len >= need)
        {
            dst = d.target;
            d.target = nullptr;
            d.fresh = 1;
        }
        else
        {
            d.frame.resize(need);
            dst = d.frame.data();
            d.fresh = 2;
            d.has_frame = true;
        }
        for (uint32_t layer = 0; layer < 2; layer++)
            for (uint32_t y = 0; y < sh; y++)
                memcpy(&dst[(size_t(y) * d.width + layer * sw) * 4],
                       &src[(size_t(layer) * sh + y) * sw * 4], size_t(sw) * 4);
        glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glDeleteSync(d.fence[slot]);
    d.fence[slot] = nullptr;
}

// Queue the frame just drawn for readback, then take the newest one the
// GPU has finished. Nothing here waits for the GPU unless the ring is
// full, so the picture shown is usually the previous frame's: the GPU
// runs a frame behind the emulation, as it does in melonDS's own window.
void read_back(MdsNds* w, MdsDisplay& d)
{
    if (!d.renderer)
        return;
    // The compositor's output for the frame just finished: 256 x (384+2)
    // at the scale, top screen first, then a 2-line gap, then the bottom.
    // In vblank that is the back buffer, put together at VCount 192 and
    // swapped in only at the end of line 262 (GPU::PresentBack).
    const int fb = d.renderer->Frames().FrontBuffer;
    d.renderer->R3D_().BindOutputTexture(w->nds->GPU.PresentBack() ? fb ^ 1 : fb);
    GLint bound = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
    glBindTexture(GL_TEXTURE_2D, 0);
    GLuint tex = GLuint(bound);
    if (!tex)
        return;
    const uint32_t out = out_scale_of(d);
    const uint32_t sw = 256 * out, sh = 192 * out;
    const size_t size = size_t(sw) * sh * 4 * 2;

    if (!d.fbo)
        glGenFramebuffers(1, &d.fbo);

    // The screens to read: in the compositor's output (2-line gap between
    // them), or shrunk to the readback scale in a work texture (no gap).
    GLuint read_fbo = d.fbo;
    uint32_t gap = 2;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, d.fbo);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    if (out < uint32_t(d.scale))
    {
        const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
        glDisable(GL_SCISSOR_TEST);
        uint32_t cur = d.scale;
        int work = 0;
        while (cur > out)
        {
            // Halve while that stays at or above the target (an exact
            // 2x2 average), then one linear step to it.
            const uint32_t to = cur / 2 >= out ? cur / 2 : out;
            const uint32_t w = 256 * to, h = 192 * 2 * to;
            if (!d.shrink_tex[work])
            {
                glGenTextures(1, &d.shrink_tex[work]);
                glGenFramebuffers(1, &d.shrink_fbo[work]);
            }
            if (d.shrink_w[work] != w || d.shrink_h[work] != h)
            {
                glBindTexture(GL_TEXTURE_2D, d.shrink_tex[work]);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glBindTexture(GL_TEXTURE_2D, 0);
                glBindFramebuffer(GL_DRAW_FRAMEBUFFER, d.shrink_fbo[work]);
                glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                                       d.shrink_tex[work], 0);
                d.shrink_w[work] = w;
                d.shrink_h[work] = h;
            }
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, d.shrink_fbo[work]);
            for (uint32_t screen = 0; screen < 2; screen++)
            {
                const GLint sy = GLint(screen * (192 + gap) * cur);
                const GLint dy = GLint(screen * 192 * to);
                glBlitFramebuffer(0, sy, 256 * cur, sy + 192 * cur, 0, dy, 256 * to, dy + 192 * to,
                                  GL_COLOR_BUFFER_BIT, GL_LINEAR);
            }
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
            read_fbo = d.shrink_fbo[work];
            glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo);
            gap = 0;
            cur = to;
            work ^= 1;
        }
        if (scissor)
            glEnable(GL_SCISSOR_TEST);
    }
    if (!d.pbo[0])
        glGenBuffers(MdsDisplay::kRing, d.pbo);

    // The frame before this one must be done on the GPU before this one
    // is queued: the GPU then holds at most this frame's work, so the
    // window's own drawing (another API on the same GPU, queued behind
    // whatever is ahead of it) never waits behind several of ours.
    {
        const int prev = (d.next + MdsDisplay::kRing - 1) % MdsDisplay::kRing;
        if (d.paced && d.fence[prev])
        {
            glClientWaitSync(d.fence[prev], GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
            collect(d, prev);
        }
    }
    // The slot about to be reused must have been collected.
    int slot = d.next;
    if (d.fence[slot])
    {
        glClientWaitSync(d.fence[slot], GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
        collect(d, slot);
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, d.pbo[slot]);
    if (d.pbo_size < size)
    {
        for (int i = 0; i < MdsDisplay::kRing; i++)
        {
            glBindBuffer(GL_PIXEL_PACK_BUFFER, d.pbo[i]);
            glBufferData(GL_PIXEL_PACK_BUFFER, size, nullptr, GL_STREAM_READ);
        }
        d.pbo_size = size;
        glBindBuffer(GL_PIXEL_PACK_BUFFER, d.pbo[slot]);
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    // The compositor writes 1.1's framebuffer byte order (BGRA, which its
    // frontend uploads and samples as is): read it back swapped into RGBA.
    for (uint32_t screen = 0; screen < 2; screen++)
        glReadPixels(0, screen * (192 + gap) * out, sw, sh, GL_BGRA, GL_UNSIGNED_BYTE,
                     reinterpret_cast<void*>(size_t(screen) * sw * sh * 4));
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    d.fence[slot] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    d.pbo_scale[slot] = out;
    d.pbo_epoch[slot] = d.epoch;
    d.pbo_settled[slot] = ++d.drawn >= kSettle;
    d.next = (slot + 1) % MdsDisplay::kRing;
    glFlush();

    // Take every finished readback, oldest first, so the newest finished
    // one is what is shown; stop at the first still in flight.
    for (int i = 1; i <= MdsDisplay::kRing; i++)
    {
        int s2 = (slot + i) % MdsDisplay::kRing;
        if (!d.fence[s2])
            continue;
        GLenum r = glClientWaitSync(d.fence[s2], 0, 0);
        if (r != GL_ALREADY_SIGNALED && r != GL_CONDITION_SATISFIED)
            break;
        collect(d, s2);
    }
}

void release_gl_objects(MdsDisplay& d)
{
    for (int i = 0; i < MdsDisplay::kRing; i++)
        if (d.fence[i])
            glDeleteSync(d.fence[i]);
    if (d.pbo[0])
        glDeleteBuffers(MdsDisplay::kRing, d.pbo);
    if (d.fbo)
        glDeleteFramebuffers(1, &d.fbo);
    for (int i = 0; i < 2; i++)
    {
        if (d.shrink_fbo[i])
            glDeleteFramebuffers(1, &d.shrink_fbo[i]);
        if (d.shrink_tex[i])
            glDeleteTextures(1, &d.shrink_tex[i]);
    }
}

} // namespace

int mds_set_display_renderer(MdsNds* w, int kind, int scale, int hires_coordinates, int better_polygons)
{
    if (scale < 1)
        scale = 1;
    if (scale > 16)
        scale = 16;
    if (kind == 0)
    {
        if (w->display)
        {
            if (current(*w->display))
            {
                w->nds->GPU.SetShadowRenderer(nullptr);
                w->display->renderer = nullptr;
                release_gl_objects(*w->display);
                release();
            }
            destroy_context(*w->display);
            delete w->display;
            w->display = nullptr;
        }
        return 1;
    }
    if (!w->display)
    {
        w->display = new MdsDisplay();
        if (!create_context(*w->display))
        {
            destroy_context(*w->display);
            delete w->display;
            w->display = nullptr;
            return 0;
        }
    }
    MdsDisplay& d = *w->display;
    if (!current(d))
        return 0;
    bool created = false;
    if (d.kind != kind || !d.renderer)
    {
        w->nds->GPU.SetShadowRenderer(nullptr);
        d.renderer = nullptr;
        std::unique_ptr<v11::Renderer3D> r3d;
        if (kind == 2)
            r3d = v11::ComputeRenderer::New();
        else
            r3d = v11::GLRenderer::New();
        if (!r3d)
        {
            release();
            return 0;
        }
        auto renderer = std::make_unique<V11Display>(w->nds->GPU, std::move(r3d));
        renderer->Reset();
        d.renderer = renderer.get();
        w->nds->GPU.SetShadowRenderer(std::move(renderer));
        d.kind = kind;
        created = true;
    }
    // New settings, then whatever shaders they need, all of them now (1.1's
    // frontend compiles them before running the next frame): the compute
    // renderer's depend on the scale and the coordinate mode.
    v11::Renderer3D& r3d = d.renderer->R3D_();
    if (kind == 2)
        static_cast<v11::ComputeRenderer&>(r3d).SetRenderSettings(scale, hires_coordinates != 0);
    else
        static_cast<v11::GLRenderer&>(r3d).SetRenderSettings(better_polygons != 0, scale);
    while (r3d.NeedsShaderCompile())
    {
        int current_step = 0, count = 0;
        r3d.ShaderCompileStep(current_step, count);
    }
    // And have the driver build them for every state they are drawn with,
    // which it otherwise does at the first frame that draws with it.
    if (created && kind != 2)
        static_cast<v11::GLRenderer&>(r3d).WarmUp();
    w->nds->GPU.ShadowMissedFrame = true;
    d.scale = scale;
    // The last frame shown stays until these settings have settled.
    d.epoch++;
    d.drawn = 0;
    release();
    return 1;
}

int mds_display_begin(MdsNds* w)
{
    return w->display && w->display->renderer && current(*w->display) ? 1 : 0;
}

void mds_display_end(MdsNds* w)
{
    // Not after a prep frame (a rollback's re-run of the tick before the
    // presented one): its front buffer holds the frame before that, drawn
    // while the console was dark, and with one frame of readback latency
    // it would be the picture shown for the whole tick.
    if (w->nds->GPU.RenderEnabled && !w->prep)
        read_back(w, *w->display);
    release();
}

const uint8_t* mds_display_frame(MdsNds* w, uint32_t* width, uint32_t* height)
{
    if (!w->display || !w->display->has_frame)
        return nullptr;
    *width = w->display->width;
    *height = w->display->height;
    return w->display->frame.data();
}

size_t mds_display_needed(MdsNds* w)
{
    if (!w->display || !w->display->renderer)
        return 0;
    const size_t s = out_scale_of(*w->display);
    return 256 * s * 192 * s * 4 * 2;
}

void mds_display_set_paced(MdsNds* w, int paced)
{
    if (w->display)
        w->display->paced = paced != 0;
}

void mds_display_set_output_scale(MdsNds* w, int scale)
{
    if (w->display)
        w->display->out_scale = scale < 0 ? 0 : scale;
}

void mds_display_set_target(MdsNds* w, uint8_t* target, size_t len)
{
    if (!w->display)
        return;
    w->display->target = target;
    w->display->target_len = target ? len : 0;
}

int mds_display_take(MdsNds* w, uint32_t* width, uint32_t* height)
{
    if (!w->display)
        return 0;
    MdsDisplay& d = *w->display;
    const int fresh = d.fresh;
    d.fresh = 0;
    *width = d.width;
    *height = d.height;
    return fresh;
}

void mds_display_free(MdsNds* w)
{
    mds_set_display_renderer(w, 0, 1, 0, 0);
}

#else // no OpenGL renderer on this build

int mds_set_display_renderer(MdsNds* w, int kind, int, int, int)
{
    return kind == 0 ? 1 : 0;
}

int mds_display_begin(MdsNds*)
{
    return 0;
}

void mds_display_end(MdsNds*) {}

const uint8_t* mds_display_frame(MdsNds*, uint32_t*, uint32_t*)
{
    return nullptr;
}

size_t mds_display_needed(MdsNds*)
{
    return 0;
}

void mds_display_set_output_scale(MdsNds*, int) {}

void mds_display_set_paced(MdsNds*, int) {}

void mds_display_set_target(MdsNds*, uint8_t*, size_t) {}

int mds_display_take(MdsNds*, uint32_t*, uint32_t*)
{
    return 0;
}

void mds_display_free(MdsNds*) {}

#endif
