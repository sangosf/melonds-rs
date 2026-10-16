// The display renderer: melonDS's OpenGL renderer (classic or compute)
// drawing a console's picture at a higher internal resolution, as the
// GPU's display-only shadow (GPU::SetShadowRenderer). The software
// renderer stays the console's own; this one only ever produces pixels
// for a host to show, so nothing chosen here can change the emulation.
//
// Each console that uses it owns an OpenGL context on a hidden window.
// The context is made current around RunFrame on whichever thread runs
// the console, and released after, so a console can move between threads
// (a rollback pair's workers, a host thread) freely. After every frame
// drawn with rendering on, both screens are read back into one RGBA8
// image, top screen on the left, as the console's display frame.

#include "instance.h"

#include <cstring>
#include <vector>

#if defined(OGLRENDERER_ENABLED) && defined(_WIN32)
#define MDS_DISPLAY_GL 1
#endif

#ifdef MDS_DISPLAY_GL
#include <windows.h>

#include "GPU_OpenGL.h"
#include "frontend/glad/glad_wgl.h"

using namespace melonDS;

struct MdsDisplay
{
    HWND hwnd = nullptr;
    HDC hdc = nullptr;
    HGLRC ctx = nullptr;
    // 1 classic, 2 compute.
    int kind = 0;
    int scale = 1;
    GLuint fbo = 0;
    std::vector<uint8_t> frame;
    std::vector<uint8_t> row;
    uint32_t width = 0;
    uint32_t height = 0;
    bool has_frame = false;
};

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

// Both output layers of the frame just drawn, into one image: top screen
// on the left. The renderer keeps row 0 at the top of the screen (its
// frontend samples it that way), so rows come out in display order.
void read_back(MdsNds* w, MdsDisplay& d)
{
    Renderer* shadow = w->nds->GPU.GetShadowRenderer();
    if (!shadow)
        return;
    void* top = nullptr;
    void* bottom = nullptr;
    shadow->GetFramebuffers(&top, &bottom);
    if (!top)
        return;
    GLuint tex = *static_cast<GLuint*>(top);
    const uint32_t sw = 256 * d.scale, sh = 192 * d.scale;
    d.width = sw * 2;
    d.height = sh;
    d.frame.resize(size_t(d.width) * d.height * 4);
    d.row.resize(size_t(sw) * sh * 4);
    if (!d.fbo)
        glGenFramebuffers(1, &d.fbo);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, d.fbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    for (uint32_t layer = 0; layer < 2; layer++)
    {
        glFramebufferTextureLayer(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, tex, 0, layer);
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glReadPixels(0, 0, sw, sh, GL_RGBA, GL_UNSIGNED_BYTE, d.row.data());
        for (uint32_t y = 0; y < sh; y++)
        {
            const uint8_t* src = &d.row[size_t(y) * sw * 4];
            uint8_t* dst = &d.frame[(size_t(y) * d.width + layer * sw) * 4];
            memcpy(dst, src, size_t(sw) * 4);
            for (uint32_t x = 0; x < sw; x++)
                dst[x * 4 + 3] = 0xFF;
        }
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    d.has_frame = true;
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
                if (w->display->fbo)
                    glDeleteFramebuffers(1, &w->display->fbo);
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
    RendererSettings settings {};
    settings.ScaleFactor = scale;
    settings.Threaded = false;
    settings.HiresCoordinates = hires_coordinates != 0;
    settings.BetterPolygons = better_polygons != 0;
    if (d.kind != kind || !w->nds->GPU.GetShadowRenderer())
    {
        w->nds->GPU.SetShadowRenderer(nullptr);
        auto renderer = std::make_unique<GLRenderer>(*w->nds, kind == 2);
        renderer->ShadowMode = true;
        if (!renderer->Init())
        {
            release();
            return 0;
        }
        renderer->Reset();
        renderer->SetRenderSettings(settings);
        while (renderer->NeedsShaderCompile())
        {
            int current_step = 0, count = 0;
            renderer->ShaderCompileStep(current_step, count);
        }
        w->nds->GPU.SetShadowRenderer(std::move(renderer));
        d.kind = kind;
    }
    else
    {
        w->nds->GPU.GetShadowRenderer()->SetRenderSettings(settings);
    }
    d.scale = scale;
    d.has_frame = false;
    release();
    return 1;
}

int mds_display_begin(MdsNds* w)
{
    return w->display && w->nds->GPU.GetShadowRenderer() && current(*w->display) ? 1 : 0;
}

void mds_display_end(MdsNds* w)
{
    if (w->nds->GPU.RenderEnabled)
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

void mds_display_free(MdsNds*) {}

#endif
