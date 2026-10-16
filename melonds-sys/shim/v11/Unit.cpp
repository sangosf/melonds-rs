// 1.1's GPU2D::Unit methods its renderer calls (src/GPU2D.cpp at 1.1), on
// the copy of the fork's engine registers (Base.h).
#include <string.h>

#include "Base.h"

namespace melonDS::v11
{
namespace GPU2D
{

void Unit::Sync(const ::melonDS::GPU2D& u)
{
    Enabled = u.Enabled;
    DispCnt = u.DispCnt;
    memcpy(BGCnt, u.BGCnt, sizeof(BGCnt));
    memcpy(BGXPos, u.BGXPos, sizeof(BGXPos));
    memcpy(BGYPos, u.BGYPos, sizeof(BGYPos));
    memcpy(BGXRef, u.BGXRef, sizeof(BGXRef));
    memcpy(BGYRef, u.BGYRef, sizeof(BGYRef));
    // The reference point this line is drawn from: the fork latches it
    // before the line is drawn and advances BGXRef after, where 1.1's
    // renderer advanced the internal one itself.
    memcpy(BGXRefInternal, u.BGXRefInternal, sizeof(BGXRefInternal));
    memcpy(BGYRefInternal, u.BGYRefInternal, sizeof(BGYRefInternal));
    memcpy(BGRotA, u.BGRotA, sizeof(BGRotA));
    memcpy(BGRotB, u.BGRotB, sizeof(BGRotB));
    memcpy(BGRotC, u.BGRotC, sizeof(BGRotC));
    memcpy(BGRotD, u.BGRotD, sizeof(BGRotD));
    memcpy(Win0Coords, u.Win0Coords, sizeof(Win0Coords));
    memcpy(Win1Coords, u.Win1Coords, sizeof(Win1Coords));
    memcpy(WinCnt, u.WinCnt, sizeof(WinCnt));
    // Bit 0 (inside vertically) is 1.1's CheckWindows, which the fork runs
    // at the same point of the line (UpdateWindows); bit 1 is the
    // horizontal state CalculateWindowMask carries across lines.
    Win0Active = (Win0Active & 0x2) | (u.Win0Active & 0x1);
    Win1Active = (Win1Active & 0x2) | (u.Win1Active & 0x1);
    memcpy(BGMosaicSize, u.BGMosaicSize, sizeof(BGMosaicSize));
    memcpy(OBJMosaicSize, u.OBJMosaicSize, sizeof(OBJMosaicSize));
    BlendCnt = u.BlendCnt;
    BlendAlpha = u.BlendAlpha;
    EVA = u.EVA;
    EVB = u.EVB;
    EVY = u.EVY;

    CaptureCnt = GPU.CaptureCnt;
    CaptureLatch = GPU.CaptureEnable;
    MasterBrightness = Num == 0 ? GPU.MasterBrightnessA : GPU.MasterBrightnessB;
    if (Num == 0)
        memcpy(DispFIFOBuffer, GPU.DispFIFOBuffer, sizeof(DispFIFOBuffer));
}

void Unit::UpdateMosaicCounters(u32 line)
{
    // Y mosaic uses incrementing 4-bit counters
    // the transformed Y position is updated every time the counter matches the MOSAIC register

    if (OBJMosaicYCount == OBJMosaicSize[1])
    {
        OBJMosaicYCount = 0;
        OBJMosaicY = line + 1;
    }
    else
    {
        OBJMosaicYCount++;
        OBJMosaicYCount &= 0xF;
    }
}

void Unit::VBlankEnd()
{
    // TODO: find out the exact time this happens
    BGXRefInternal[0] = BGXRef[0];
    BGXRefInternal[1] = BGXRef[1];
    BGYRefInternal[0] = BGYRef[0];
    BGYRefInternal[1] = BGYRef[1];

    BGMosaicY = 0;
    BGMosaicYMax = BGMosaicSize[1];
}

u16* Unit::GetBGExtPal(u32 slot, u32 pal)
{
    const u32 PaletteSize = 256 * 2;
    const u32 SlotSize = PaletteSize * 16;
    return (u16*)&(Num == 0
         ? GPU.VRAMFlat_ABGExtPal
         : GPU.VRAMFlat_BBGExtPal)[slot * SlotSize + pal * PaletteSize];
}

u16* Unit::GetOBJExtPal()
{
    return Num == 0
         ? (u16*)GPU.VRAMFlat_AOBJExtPal
         : (u16*)GPU.VRAMFlat_BOBJExtPal;
}

void Unit::CalculateWindowMask(u32 line, u8* windowMask, const u8* objWindow)
{
    for (u32 i = 0; i < 256; i++)
        windowMask[i] = WinCnt[2]; // window outside

    if (DispCnt & (1<<15))
    {
        // OBJ window
        for (int i = 0; i < 256; i++)
        {
            if (objWindow[i])
                windowMask[i] = WinCnt[3];
        }
    }

    if (DispCnt & (1<<14))
    {
        // window 1
        u8 x1 = Win1Coords[0];
        u8 x2 = Win1Coords[1];

        for (int i = 0; i < 256; i++)
        {
            if (i == x2)      Win1Active &= ~0x2;
            else if (i == x1) Win1Active |=  0x2;

            if (Win1Active == 0x3) windowMask[i] = WinCnt[1];
        }
    }

    if (DispCnt & (1<<13))
    {
        // window 0
        u8 x1 = Win0Coords[0];
        u8 x2 = Win0Coords[1];

        for (int i = 0; i < 256; i++)
        {
            if (i == x2)      Win0Active &= ~0x2;
            else if (i == x1) Win0Active |=  0x2;

            if (Win0Active == 0x3) windowMask[i] = WinCnt[0];
        }
    }
}

void Unit::GetBGVRAM(u8*& data, u32& mask) const
{
    if (Num == 0)
    {
        data = GPU.VRAMFlat_ABG;
        mask = 0x7FFFF;
    }
    else
    {
        data = GPU.VRAMFlat_BBG;
        mask = 0x1FFFF;
    }
}

void Unit::GetOBJVRAM(u8*& data, u32& mask) const
{
    if (Num == 0)
    {
        data = GPU.VRAMFlat_AOBJ;
        mask = 0x3FFFF;
    }
    else
    {
        data = GPU.VRAMFlat_BOBJ;
        mask = 0x1FFFF;
    }
}

}
}
