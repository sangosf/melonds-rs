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
        if (Hash2D)
            hash_2d();
        // The frame's 2D is all drawn: put it together with the 3D.
        R3D->Blit(Out);
        if (AfterBlit)
            AfterBlit(AfterBlitCtx, Out.FrontBuffer ^ 1);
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

    // Called after each compose with the compositor output it drew into
    // (early_share), while the display has it set for a run.
    void (*AfterBlit)(void*, int) = nullptr;
    void* AfterBlitCtx = nullptr;

private:
    static constexpr size_t kFbSize = (256*3 + 1) * 192;

    // MDS_HASH2D=<file>: a check on the software 2D, for changes to it
    // that must not change a pixel. At every vblank a frame is composed,
    // one line is appended with a hash of each of the two 2D framebuffers
    // the compositor is about to read (all 769 words of every line).
    static FILE* Hash2D;
    void hash_2d()
    {
        const int back = Out.FrontBuffer ^ 1;
        uint64_t h[2];
        for (int e = 0; e < 2; e++)
        {
            const u32* p = Out.Framebuffer[back][e].get();
            uint64_t x = 0xcbf29ce484222325ull;
            for (size_t i = 0; i < kFbSize; i++)
                x = (x ^ p[i]) * 0x100000001b3ull;
            h[e] = x;
        }
        // Tagged with the display: consoles on other threads interleave.
        fprintf(Hash2D, "%p %016llx %016llx\n", static_cast<void*>(this), (unsigned long long)h[0],
                (unsigned long long)h[1]);
        fflush(Hash2D);
    }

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

FILE* V11Display::Hash2D = []() -> FILE* {
    const char* path = getenv("MDS_HASH2D");
    return path && *path ? fopen(path, "w") : nullptr;
}();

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
    // Time spent in timed_wait since mds_display_end last took it.
    uint64_t gpu_wait_ns = 0;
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

    // Shared images (mds_display_share): memory the window's own graphics
    // API made, imported here, so a frame goes from GPU to GPU. A frame
    // is drawn into the slot the host names (share_target) instead of
    // being read back, and waited for, so it is whole when the host is
    // told. share_state: 0 none, 1 handles waiting to be imported (here,
    // where the context is current), 2 in use, -1 failed.
    static constexpr int kShareMax = 8;
    int share_state = 0;
    int share_count = 0;
    uint64_t share_handles[kShareMax] = {};
    uint64_t share_mem_size = 0;
    uint32_t share_width = 0;
    uint32_t share_height = 0;
    bool share_srgb = false;
    GLuint share_mem[kShareMax] = {};
    GLuint share_tex[kShareMax] = {};
    GLuint share_fbo[kShareMax] = {};
    int share_target = -1;
    // The slot the last frame went into, for mds_display_take (-1 none).
    int share_written = -1;
    GLuint share_prog = 0;
    GLint share_src_loc = -1;
    GLint share_from_loc = -1;
    GLuint share_vao = 0;
    // The early share (early_share): the frame drawn into the target slot
    // right at the compose, fenced and flushed, and the compositor output
    // it came from. Lives within one run; mds_display_end waits on it.
    GLsync early_fence = nullptr;
    int early_buffer = -1;
    int early_slot = -1;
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

// GL_EXT_memory_object(_win32), not in glad: loaded by hand.
typedef void (APIENTRY* PFN_CreateMemoryObjects)(GLsizei, GLuint*);
typedef void (APIENTRY* PFN_DeleteMemoryObjects)(GLsizei, const GLuint*);
typedef void (APIENTRY* PFN_MemoryObjectParameteriv)(GLuint, GLenum, const GLint*);
typedef void (APIENTRY* PFN_ImportMemoryWin32Handle)(GLuint, GLuint64, GLenum, void*);
typedef void (APIENTRY* PFN_TexStorageMem2D)(GLenum, GLsizei, GLenum, GLsizei, GLsizei, GLuint, GLuint64);
constexpr GLenum kHandleTypeOpaqueWin32 = 0x9587;
constexpr GLenum kDedicatedMemoryObject = 0x9581;
constexpr GLenum kTextureTiling = 0x9580;
constexpr GLenum kOptimalTiling = 0x9584;

struct MemoryObjectFns
{
    PFN_CreateMemoryObjects create = nullptr;
    PFN_DeleteMemoryObjects destroy = nullptr;
    PFN_MemoryObjectParameteriv param = nullptr;
    PFN_ImportMemoryWin32Handle import = nullptr;
    PFN_TexStorageMem2D storage = nullptr;
    bool ok() const { return create && destroy && param && import && storage; }
};

bool has_extension(const char* name)
{
    GLint n = 0;
    glGetIntegerv(GL_NUM_EXTENSIONS, &n);
    for (GLint i = 0; i < n; i++)
    {
        const char* e = reinterpret_cast<const char*>(glGetStringi(GL_EXTENSIONS, i));
        if (e && !strcmp(e, name))
            return true;
    }
    return false;
}

const MemoryObjectFns& memory_object_fns()
{
    static MemoryObjectFns f;
    static bool tried = false;
    if (!tried)
    {
        tried = true;
        if (has_extension("GL_EXT_memory_object") && has_extension("GL_EXT_memory_object_win32"))
        {
            f.create = (PFN_CreateMemoryObjects)wglGetProcAddress("glCreateMemoryObjectsEXT");
            f.destroy = (PFN_DeleteMemoryObjects)wglGetProcAddress("glDeleteMemoryObjectsEXT");
            f.param = (PFN_MemoryObjectParameteriv)wglGetProcAddress("glMemoryObjectParameterivEXT");
            f.import = (PFN_ImportMemoryWin32Handle)wglGetProcAddress("glImportMemoryWin32HandleEXT");
            f.storage = (PFN_TexStorageMem2D)wglGetProcAddress("glTexStorageMem2DEXT");
        }
    }
    return f;
}

void release_share(MdsDisplay& d)
{
    const MemoryObjectFns& f = memory_object_fns();
    for (int i = 0; i < d.share_count; i++)
    {
        if (d.share_fbo[i])
            glDeleteFramebuffers(1, &d.share_fbo[i]);
        if (d.share_tex[i])
            glDeleteTextures(1, &d.share_tex[i]);
        if (d.share_mem[i] && f.ok())
            f.destroy(1, &d.share_mem[i]);
        d.share_fbo[i] = d.share_tex[i] = d.share_mem[i] = 0;
    }
}

GLuint compile_shader(GLenum type, const char* src)
{
    GLuint sh = glCreateShader(type);
    glShaderSource(sh, 1, &src, nullptr);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok)
    {
        glDeleteShader(sh);
        return 0;
    }
    return sh;
}

// The copy into a shared image: texel for texel (the source is at the
// output size already), red and blue swapped (the compositor keeps
// melonDS's BGRA byte order), one screen per draw.
bool share_program(MdsDisplay& d)
{
    if (d.share_prog)
        return true;
    static const char* vs =
        "#version 150\n"
        "void main() {\n"
        "  vec2 p = vec2((gl_VertexID & 1) * 4 - 1, (gl_VertexID & 2) * 2 - 1);\n"
        "  gl_Position = vec4(p, 0.0, 1.0);\n"
        "}\n";
    static const char* fs =
        "#version 150\n"
        "uniform sampler2D src;\n"
        "uniform ivec2 from;\n"
        "out vec4 color;\n"
        "void main() {\n"
        "  color = texelFetch(src, ivec2(gl_FragCoord.xy) + from, 0).bgra;\n"
        "}\n";
    GLuint v = compile_shader(GL_VERTEX_SHADER, vs);
    GLuint f = compile_shader(GL_FRAGMENT_SHADER, fs);
    if (!v || !f)
    {
        if (v) glDeleteShader(v);
        if (f) glDeleteShader(f);
        return false;
    }
    GLuint prog = glCreateProgram();
    glAttachShader(prog, v);
    glAttachShader(prog, f);
    glBindFragDataLocation(prog, 0, "color");
    glLinkProgram(prog);
    glDeleteShader(v);
    glDeleteShader(f);
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok)
    {
        glDeleteProgram(prog);
        return false;
    }
    d.share_prog = prog;
    d.share_src_loc = glGetUniformLocation(prog, "src");
    d.share_from_loc = glGetUniformLocation(prog, "from");
    glGenVertexArrays(1, &d.share_vao);
    return true;
}

// Import the handles the host gave (mds_display_share). On failure the
// share is off for good on this display, and frames are read back.
void import_share(MdsDisplay& d)
{
    const MemoryObjectFns& f = memory_object_fns();
    if (!f.ok() || !share_program(d))
    {
        d.share_state = -1;
        return;
    }
    while (glGetError() != GL_NO_ERROR) {}
    for (int i = 0; i < d.share_count; i++)
    {
        f.create(1, &d.share_mem[i]);
        const GLint dedicated = GL_TRUE;
        f.param(d.share_mem[i], kDedicatedMemoryObject, &dedicated);
        f.import(d.share_mem[i], d.share_mem_size, kHandleTypeOpaqueWin32,
                 reinterpret_cast<void*>(uintptr_t(d.share_handles[i])));
        glGenTextures(1, &d.share_tex[i]);
        glBindTexture(GL_TEXTURE_2D, d.share_tex[i]);
        glTexParameteri(GL_TEXTURE_2D, kTextureTiling, kOptimalTiling);
        f.storage(GL_TEXTURE_2D, 1, d.share_srgb ? GL_SRGB8_ALPHA8 : GL_RGBA8, d.share_width, d.share_height,
                  d.share_mem[i], 0);
        glBindTexture(GL_TEXTURE_2D, 0);
        glGenFramebuffers(1, &d.share_fbo[i]);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, d.share_fbo[i]);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, d.share_tex[i], 0);
        const bool complete = glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        if (!complete || glGetError() != GL_NO_ERROR)
        {
            release_share(d);
            d.share_state = -1;
            return;
        }
    }
    // The handles were the host's to give; GL holds its own reference now.
    d.share_state = 2;
}

// Draw the frame (in `src`, `out` times native, screens stacked with a
// `gap`-line gap) into the target slot, side by side, and wait for it.
// False when there is no usable slot: the frame is read back instead.
// A blocking wait for the GPU, its time counted (mds_take_frame_stats).
void timed_wait(MdsDisplay& d, GLsync sync)
{
    const uint64_t t0 = mds_now_ns();
    glClientWaitSync(sync, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
    d.gpu_wait_ns += mds_now_ns() - t0;
}

// With `early` (early_share) the frame only counts as drawn when it is
// shown (read_back), so an unsettled one is left to read_back, and the
// fence is kept for read_back to wait on.
bool share_write(MdsDisplay& d, GLuint src, uint32_t out, uint32_t gap, bool early = false)
{
    if (d.share_state == 1)
        import_share(d);
    if (d.share_state != 2 || d.share_target < 0 || d.share_target >= d.share_count)
        return false;
    const uint32_t sw = 256 * out, sh = 192 * out;
    if (d.share_width != sw * 2 || d.share_height != sh)
        return false;
    const int slot = d.share_target;
    if (early)
    {
        if (d.drawn + 1 < kSettle)
            return false;
    }
    else if (++d.drawn < kSettle)
        return true;

    GLint prev_prog = 0, prev_vao = 0, prev_fbo = 0, prev_tex = 0, prev_active = 0;
    GLint vp[4];
    glGetIntegerv(GL_CURRENT_PROGRAM, &prev_prog);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &prev_vao);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prev_fbo);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prev_active);
    glGetIntegerv(GL_VIEWPORT, vp);
    const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
    const GLboolean blend = glIsEnabled(GL_BLEND);
    const GLboolean depth = glIsEnabled(GL_DEPTH_TEST);
    const GLboolean stencil = glIsEnabled(GL_STENCIL_TEST);
    const GLboolean cull = glIsEnabled(GL_CULL_FACE);
    const GLboolean srgb = glIsEnabled(GL_FRAMEBUFFER_SRGB);
    // The classic 3D renderer can leave draw buffer 0's color writes off
    // (a shadow mask polygon last, no fog or edge pass after it).
    GLboolean mask[4];
    glGetBooleani_v(GL_COLOR_WRITEMASK, 0, mask);
    glColorMaski(0, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_FRAMEBUFFER_SRGB);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);

    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, d.share_fbo[slot]);
    glUseProgram(d.share_prog);
    glBindVertexArray(d.share_vao);
    glBindTexture(GL_TEXTURE_2D, src);
    glUniform1i(d.share_src_loc, 0);
    for (uint32_t screen = 0; screen < 2; screen++)
    {
        // Screen `screen` lands at x = screen * sw; its texels start at
        // y = screen * (192 + gap) * out in the source.
        glViewport(GLint(screen * sw), 0, GLsizei(sw), GLsizei(sh));
        glUniform2i(d.share_from_loc, -GLint(screen * sw), GLint(screen * (192 + gap) * out));
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }

    glBindTexture(GL_TEXTURE_2D, GLuint(prev_tex));
    glActiveTexture(GLenum(prev_active));
    glBindVertexArray(GLuint(prev_vao));
    glUseProgram(GLuint(prev_prog));
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, GLuint(prev_fbo));
    glViewport(vp[0], vp[1], vp[2], vp[3]);
    if (scissor) glEnable(GL_SCISSOR_TEST);
    if (blend) glEnable(GL_BLEND);
    if (depth) glEnable(GL_DEPTH_TEST);
    if (stencil) glEnable(GL_STENCIL_TEST);
    if (cull) glEnable(GL_CULL_FACE);
    if (srgb) glEnable(GL_FRAMEBUFFER_SRGB);
    glColorMaski(0, mask[0], mask[1], mask[2], mask[3]);

    // Whole before the host hears of it: the window samples it as soon as
    // it is told, on another API that cannot wait on this one's fences.
    GLsync done = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    if (early)
    {
        // Sent now, so the GPU does it while the console runs the rest of
        // the frame; a later compose in the same run replaces it (the GPU
        // does commands in order, so the newer fence covers both).
        if (d.early_fence)
            glDeleteSync(d.early_fence);
        d.early_fence = done;
        d.early_slot = slot;
        glFlush();
        return true;
    }
    timed_wait(d, done);
    glDeleteSync(done);
    d.share_written = slot;
    d.share_target = -1;
    d.fresh = 3;
    return true;
}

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

// The picture of compositor output `buffer` as read_back and share_write
// take it: in the compositor's output (2-line gap between the screens),
// or shrunk to the readback scale in a work texture (no gap). Leaves the
// read framebuffer bound to it. False when there is no output texture.
bool picture_source(MdsDisplay& d, int buffer, GLuint& read_fbo, GLuint& read_tex, uint32_t& gap)
{
    d.renderer->R3D_().BindOutputTexture(buffer);
    GLint bound = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
    glBindTexture(GL_TEXTURE_2D, 0);
    GLuint tex = GLuint(bound);
    if (!tex)
        return false;
    const uint32_t out = out_scale_of(d);

    if (!d.fbo)
        glGenFramebuffers(1, &d.fbo);

    // The screens to read: in the compositor's output (2-line gap between
    // them), or shrunk to the readback scale in a work texture (no gap).
    read_fbo = d.fbo;
    read_tex = tex;
    gap = 2;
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
            read_tex = d.shrink_tex[work];
            glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo);
            gap = 0;
            cur = to;
            work ^= 1;
        }
        if (scissor)
            glEnable(GL_SCISSOR_TEST);
    }
    return true;
}

// MDS_NO_EARLY_SHARE=1 draws a shared frame only at mds_display_end, as
// before. For A/B runs.
static const bool EarlyShare = [] {
    const char* v = getenv("MDS_NO_EARLY_SHARE");
    return !(v && v[0] && v[0] != '0');
}();

// Right after the compose (V11Display::AfterBlit, set for a run that
// presents into a shared image): the frame into the target slot now, with
// a fence, and flushed. read_back used to do this at the end of the run,
// behind the next frame's 3D (kicked at VCount 215), and then wait for
// all of it; now the GPU does it while the console runs the rest of the
// frame, and read_back waits only for what is left of it. The same
// picture, the same slot: only when the GPU does it changes. The 3D
// renderer's GL state is left as it was.
void early_share(void* ctx, int buffer)
{
    MdsDisplay& d = *static_cast<MdsDisplay*>(ctx);
    // Only the newest compose's share counts (a fence left from an older
    // one is replaced or dropped).
    d.early_buffer = -1;
    if (!d.renderer)
        return;
    GLint read = 0, draw = 0, active = 0, tex = 0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex);
    GLuint read_fbo = 0, read_tex = 0;
    uint32_t gap = 0;
    if (picture_source(d, buffer, read_fbo, read_tex, gap) &&
        share_write(d, read_tex, out_scale_of(d), gap, true))
        d.early_buffer = buffer;
    glActiveTexture(GLenum(active));
    glBindTexture(GL_TEXTURE_2D, GLuint(tex));
    glBindFramebuffer(GL_READ_FRAMEBUFFER, GLuint(read));
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, GLuint(draw));
}

// Forget the readbacks still queued: a frame has gone into a shared image
// since, so each is older than what is shown. Left in the ring, the next
// frame read back (the size shown changed) would bring one out first:
// a picture from the last time frames were read back, the white screens a
// game starts with even.
void drop_readbacks(MdsDisplay& d)
{
    for (int i = 0; i < MdsDisplay::kRing; i++)
        if (d.fence[i])
        {
            glDeleteSync(d.fence[i]);
            d.fence[i] = nullptr;
        }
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
    const int buffer = w->nds->GPU.PresentBack() ? fb ^ 1 : fb;
    if (d.early_fence)
    {
        GLsync f = d.early_fence;
        d.early_fence = nullptr;
        if (buffer == d.early_buffer)
        {
            // Already in the slot (early_share): only its end to wait for.
            ++d.drawn;
            timed_wait(d, f);
            glDeleteSync(f);
            drop_readbacks(d);
            d.share_written = d.early_slot;
            d.share_target = -1;
            d.fresh = 3;
            // What was queued after it (the next frame's 3D) starts now.
            glFlush();
            return;
        }
        // Another frame is the one shown: drawn into the slot again below.
        glDeleteSync(f);
    }
    GLuint read_fbo = 0, read_tex = 0;
    uint32_t gap = 0;
    if (!picture_source(d, buffer, read_fbo, read_tex, gap))
        return;
    const uint32_t out = out_scale_of(d);
    const uint32_t sw = 256 * out, sh = 192 * out;
    const size_t size = size_t(sw) * sh * 4 * 2;
    // Into a shared image when the host gave one that fits: no readback.
    if (share_write(d, read_tex, out, gap))
    {
        drop_readbacks(d);
        return;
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
            timed_wait(d, d.fence[prev]);
            collect(d, prev);
        }
    }
    // The slot about to be reused must have been collected.
    int slot = d.next;
    if (d.fence[slot])
    {
        timed_wait(d, d.fence[slot]);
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
    release_share(d);
    if (d.share_prog)
        glDeleteProgram(d.share_prog);
    if (d.share_vao)
        glDeleteVertexArrays(1, &d.share_vao);
    d.share_prog = 0;
    d.share_vao = 0;
    if (d.share_state == 2)
        d.share_state = 1;
    for (int i = 0; i < MdsDisplay::kRing; i++)
        if (d.fence[i])
            glDeleteSync(d.fence[i]);
    if (d.early_fence)
        glDeleteSync(d.early_fence);
    d.early_fence = nullptr;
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

// MDS_NO_SKIP_DARK_CURRENT=1 makes the context current for dark frames
// too, as before. For A/B runs.
static const bool SkipDarkCurrent = [] {
    const char* v = getenv("MDS_NO_SKIP_DARK_CURRENT");
    return !(v && v[0] && v[0] != '0');
}();

int mds_display_begin(MdsNds* w)
{
    // A dark frame (a rollback's re-run, a hidden console) never calls
    // into the display: every shadow call the GPU makes that reaches GL
    // is gated on RenderEnabled, and mds_display_end, which reads back,
    // is skipped when this says 0. So the context switch, a driver call
    // that costs ~0.1 ms, buys it nothing.
    if (SkipDarkCurrent && !w->nds->GPU.RenderEnabled)
        return 0;
    if (!(w->display && w->display->renderer && current(*w->display)))
        return 0;
    // A run whose frame is presented into a shared image: drawn into it
    // right at the compose (early_share). Not for a prep run, whose
    // frame is never shown.
    MdsDisplay& d = *w->display;
    const bool early = EarlyShare && w->nds->GPU.RenderEnabled && !w->prep && d.share_state > 0;
    d.renderer->AfterBlit = early ? early_share : nullptr;
    d.renderer->AfterBlitCtx = early ? &d : nullptr;
    return 1;
}

void mds_display_end(MdsNds* w)
{
    // Not after a prep frame (a rollback's re-run of the tick before the
    // presented one): its front buffer holds the frame before that, drawn
    // while the console was dark, and with one frame of readback latency
    // it would be the picture shown for the whole tick.
    if (w->nds->GPU.RenderEnabled && !w->prep)
        read_back(w, *w->display);
    MdsDisplay& d = *w->display;
    if (d.renderer)
        d.renderer->AfterBlit = nullptr;
    if (d.early_fence)
    {
        // Not taken by read_back (a share that went unused).
        glDeleteSync(d.early_fence);
        d.early_fence = nullptr;
    }
    w->stat_gpu_wait_ns += w->display->gpu_wait_ns;
    w->display->gpu_wait_ns = 0;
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
    *width = fresh == 3 ? d.share_width : d.width;
    *height = fresh == 3 ? d.share_height : d.height;
    return fresh;
}

int mds_display_share(MdsNds* w, const uint64_t* handles, int count, uint64_t mem_size, uint32_t width,
                      uint32_t height, int srgb)
{
    if (!w->display)
        return 0;
    MdsDisplay& d = *w->display;
    if (d.share_state == 2 || d.share_count)
    {
        // The old images go first; that needs the context.
        if (current(d))
        {
            release_share(d);
            release();
        }
        d.share_count = 0;
    }
    d.share_state = 0;
    d.share_target = -1;
    d.share_written = -1;
    if (!handles || count <= 0)
        return 1;
    if (count > MdsDisplay::kShareMax)
        return 0;
    for (int i = 0; i < count; i++)
        d.share_handles[i] = handles[i];
    d.share_count = count;
    d.share_mem_size = mem_size;
    d.share_width = width;
    d.share_height = height;
    d.share_srgb = srgb != 0;
    d.share_state = 1;
    return 1;
}

int mds_display_share_state(MdsNds* w)
{
    return w->display ? w->display->share_state : 0;
}

void mds_display_share_target(MdsNds* w, int slot)
{
    if (w->display)
        w->display->share_target = slot;
}

int mds_display_share_written(MdsNds* w)
{
    return w->display ? w->display->share_written : -1;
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

int mds_display_share(MdsNds*, const uint64_t*, int, uint64_t, uint32_t, uint32_t, int)
{
    return 0;
}

int mds_display_share_state(MdsNds*)
{
    return 0;
}

void mds_display_share_target(MdsNds*, int) {}

int mds_display_share_written(MdsNds*)
{
    return -1;
}

int mds_display_take(MdsNds*, uint32_t*, uint32_t*)
{
    return 0;
}

void mds_display_free(MdsNds*) {}

#endif
