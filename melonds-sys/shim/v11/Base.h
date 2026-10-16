// melonDS 1.1's renderer interfaces, for its renderer code vendored in this
// directory (from the 1.1 release, namespace melonDS::v11), fed from the
// fork's GPU state. The vendored code draws the display renderer's picture
// only (shim/display.cpp): it never writes emulated state.
//
// Changes to the vendored files, all marked "v11:":
// - 1.1's GPU2D::Unit is a copy of the fork's engine registers (Unit
//   below), refreshed before every line, so 1.1's renderer can keep its own
//   counters in it without touching the console's;
// - 3D is always accelerated, and display capture is left to the console's
//   own renderer (it writes VRAM, which this one then shows);
// - the 2D framebuffers and the front buffer index the compositor reads
//   live in Frames rather than in 1.1's GPU.
#ifndef MDS_V11_BASE_H
#define MDS_V11_BASE_H

#include <memory>

#include "GPU.h"
#include "GPU2D.h"
#include "GPU3D.h"

namespace melonDS::v11
{

// 1.1's GPU::Framebuffer and GPU::FrontBuffer: what the 2D renderer draws
// into and the compositor reads.
struct Frames
{
    int FrontBuffer = 0;
    std::unique_ptr<u32[]> Framebuffer[2][2];
};

// 1.1's src/GPU3D.h Renderer3D.
class Renderer3D
{
public:
    virtual ~Renderer3D() = default;

    Renderer3D(const Renderer3D&) = delete;
    Renderer3D& operator=(const Renderer3D&) = delete;

    virtual void Reset(GPU& gpu) = 0;

    const bool Accelerated;

    virtual void VCount144(GPU& gpu) {};
    virtual void Stop(const Frames& gpu) {}
    virtual void RenderFrame(GPU& gpu) = 0;
    virtual void RestartFrame(GPU& gpu) {};
    virtual u32* GetLine(int line) = 0;
    virtual void Blit(const Frames& gpu) {};

    virtual void SetupAccelFrame() {}
    virtual void PrepareCaptureFrame() {}
    virtual void BindOutputTexture(int buffer) {}

    virtual bool NeedsShaderCompile() { return false; }
    virtual void ShaderCompileStep(int& current, int& count) {}

protected:
    Renderer3D(bool accelerated) : Accelerated(accelerated) {}
};

namespace GPU2D
{

// 1.1's src/GPU2D.h Unit, the part its renderer reads.
class Unit
{
public:
    Unit(u32 num, melonDS::GPU& gpu) : Num(num), GPU(gpu) {}

    // The engine's registers as they are now, from the console. What 1.1
    // counts itself (the mosaic counters, the horizontal window state)
    // stays as this copy left it.
    void Sync(const ::melonDS::GPU2D& unit);

    void VBlankEnd();

    u16* GetBGExtPal(u32 slot, u32 pal);
    u16* GetOBJExtPal();

    void GetBGVRAM(u8*& data, u32& mask) const;
    void GetOBJVRAM(u8*& data, u32& mask) const;

    void UpdateMosaicCounters(u32 line);
    void CalculateWindowMask(u32 line, u8* windowMask, const u8* objWindow);

    u32 Num;
    bool Enabled = false;

    u16 DispFIFOBuffer[256] {};

    u32 DispCnt = 0;
    u16 BGCnt[4] {};

    u16 BGXPos[4] {};
    u16 BGYPos[4] {};

    s32 BGXRef[2] {};
    s32 BGYRef[2] {};
    s32 BGXRefInternal[2] {};
    s32 BGYRefInternal[2] {};
    s16 BGRotA[2] {};
    s16 BGRotB[2] {};
    s16 BGRotC[2] {};
    s16 BGRotD[2] {};

    u8 Win0Coords[4] {};
    u8 Win1Coords[4] {};
    u8 WinCnt[4] {};
    u32 Win0Active = 0;
    u32 Win1Active = 0;

    u8 BGMosaicSize[2] {};
    u8 OBJMosaicSize[2] {};
    u8 BGMosaicY = 0, BGMosaicYMax = 0;
    u8 OBJMosaicYCount = 0, OBJMosaicY = 0, OBJMosaicYMax = 0;

    u16 BlendCnt = 0;
    u16 BlendAlpha = 0;
    u8 EVA = 0, EVB = 0;
    u8 EVY = 0;

    bool CaptureLatch = false;
    u32 CaptureCnt = 0;

    u16 MasterBrightness = 0;

private:
    melonDS::GPU& GPU;
};

// 1.1's src/GPU2D.h Renderer2D.
class Renderer2D
{
public:
    virtual ~Renderer2D() {}

    virtual void DrawScanline(u32 line, Unit* unit) = 0;
    virtual void DrawSprites(u32 line, Unit* unit) = 0;

    virtual void VBlankEnd(Unit* unitA, Unit* unitB) = 0;

    void SetFramebuffer(u32* unitA, u32* unitB)
    {
        Framebuffer[0] = unitA;
        Framebuffer[1] = unitB;
    }

    // v11: the 3D renderer in use (1.1's GPU3D::GetCurrentRenderer()).
    Renderer3D* Current3D = nullptr;

protected:
    u32* Framebuffer[2];

    Unit* CurUnit;
};

}

}

#endif
