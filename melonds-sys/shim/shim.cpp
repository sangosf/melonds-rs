// The C ABI over the melonDS core: one C function per thing the Rust
// side can ask a console to do, and nothing else. Every entry point here
// is a translation — C types to C++ ones, a handle to an instance — and
// anything that has to decide something belongs on one side or the other
// of this file, not in it.
//
// The embedder's other half, the Platform:: implementation melonDS
// resolves at link time, is in platform.cpp.

#include "instance.h"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>

#include "Args.h"
#include "NDSCart.h"
#include "SPI_Firmware.h"
#include "Savestate.h"

using namespace melonDS;

MdsHostVtable g_host = {};

void mds_set_host_vtable(const MdsHostVtable* vt)
{
    if (vt)
        g_host = *vt;
    else
        g_host = {};
}

MdsNds* mds_nds_new(const uint8_t* rom, uint32_t rom_len, const uint8_t* save, uint32_t save_len, int instance_id,
                    void* userdata)
{
    return mds_nds_new_with_firmware_color(rom, rom_len, save, save_len, instance_id, userdata, -1);
}

MdsNds* mds_nds_new_with_firmware_color(const uint8_t* rom, uint32_t rom_len, const uint8_t* save, uint32_t save_len,
                                        int instance_id, void* userdata, int firmware_color)
{
    if (firmware_color < -1 || firmware_color > 15)
        return nullptr;

    auto wrapper = std::make_unique<MdsNds>();
    wrapper->userdata = userdata;

    NDSArgs args {};
    // Defaults from Args.h already give FreeBIOS images and JITArgs(),
    // and where the JIT is built in a console starts on it (mds_set_jit
    // takes it off). Compiling a block only reads it and a savestate
    // load invalidates just the code it rewrote, so a console runs the
    // same on the JIT whatever states it went through.
    args.Firmware = Firmware(0);
    // The SPU mixes one sample every 1,024 master-clock cycles. Feeding
    // that exact rate to melonDS makes blip_buf's ratio 512:1 (its clock
    // is the 16.756991 MHz half-rate), so the embedder receives the
    // console's native samples instead of melonDS first converting them
    // to its frontend-oriented 48 kHz default.
    args.OutputSampleRate = 33513982.0 / 1024.0;

    // Uniquify the generated firmware's MAC per instance, mirroring
    // EmuInstance::customizeFirmware — distinct MACs are what let two
    // instances associate over the emulated airwaves.
    if (instance_id > 0)
    {
        auto& header = args.Firmware.GetHeader();
        MacAddress mac;
        memcpy(&mac, header.MacAddr.data(), sizeof(MacAddress));
        mac[3] += instance_id;
        mac[4] += instance_id * 0x44;
        mac[5] += instance_id * 0x10;
        mac[0] &= 0xFC;
        header.MacAddr = mac;
        header.UpdateChecksum();
        args.Firmware.UpdateChecksums();
    }

    if (firmware_color >= 0)
    {
        // Either of the two user settings copies can be selected at boot.
        for (auto& user : args.Firmware.GetUserData())
        {
            user.FavoriteColor = static_cast<u8>(firmware_color);
            user.UpdateChecksum();
        }
    }

    NDSCart::NDSCartArgs cart_args {};
    if (save && save_len > 0)
    {
        cart_args.SRAM = std::make_unique<u8[]>(save_len);
        memcpy(cart_args.SRAM.get(), save, save_len);
        cart_args.SRAMLength = save_len;
    }
    auto cart = NDSCart::ParseROM(rom, rom_len, wrapper.get(), std::move(cart_args));
    if (!cart)
        return nullptr;

    wrapper->nds = wrapper->memory.Create(std::move(args), wrapper.get());
    wrapper->nds->GPU.OutputUnpackedBgr666 = true;
    // For comparisons: MELONDS_PRESENT_FINISHED=0 hands frames over a
    // run later, as before GPU::PresentFinished.
    if (const char* e = getenv("MELONDS_PRESENT_FINISHED"))
        wrapper->nds->GPU.PresentFinished = e[0] != '0';
    wrapper->nds->SetNDSCart(std::move(cart));
    return wrapper.release();
}

// display.cpp's side of a frame and a console's end.
int mds_display_begin(MdsNds* w);
void mds_display_end(MdsNds* w);
void mds_display_free(MdsNds* w);

void mds_nds_free(MdsNds* w)
{
    // The display renderer's GL objects go with its context current.
    mds_display_free(w);
    // ConsoleMemory takes the console with it, in the right order.
    delete w;
}

void mds_rtc_set(MdsNds* w, int year, int month, int day, int hour, int minute, int second)
{
    w->nds->RTC.SetDateTime(year, month, day, hour, minute, second);
}

void mds_boot(MdsNds* w)
{
    w->nds->Reset();
    w->nds->SetupDirectBoot("rom.nds");
    w->nds->Start();
}

uint64_t mds_now_ns()
{
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count());
}

uint32_t mds_run_frame(MdsNds* w)
{
    // With a display renderer, its context is current for the frame.
    const bool drawn = w->nds->GPU.RenderEnabled;
    const uint64_t t0 = mds_now_ns();
    bool display = mds_display_begin(w) != 0;
    uint32_t lines = w->nds->RunFrame();
    const uint64_t t1 = mds_now_ns();
    if (display)
        mds_display_end(w);
    const uint64_t t2 = mds_now_ns();
    w->stat_frames++;
    w->stat_run_ns += t1 - t0;
    if (drawn)
    {
        w->stat_drawn++;
        w->stat_drawn_run_ns += t1 - t0;
        w->stat_present_ns += t2 - t1;
    }
    return lines;
}

void mds_take_frame_stats(MdsNds* w, uint64_t* out)
{
    out[0] = w->stat_frames;
    out[1] = w->stat_run_ns;
    out[2] = w->stat_drawn;
    out[3] = w->stat_drawn_run_ns;
    out[4] = w->stat_present_ns;
    out[5] = w->stat_gpu_wait_ns;
    w->stat_frames = w->stat_run_ns = w->stat_drawn = w->stat_drawn_run_ns = 0;
    w->stat_present_ns = w->stat_gpu_wait_ns = 0;
}

void mds_set_keys(MdsNds* w, uint32_t keys)
{
    // SetKeyMask wants the raw register view: bit set = key released.
    w->nds->SetKeyMask(~keys & 0xFFF);
}

void mds_touch(MdsNds* w, uint16_t x, uint16_t y)
{
    w->nds->TouchScreen(x, y);
}

void mds_release_screen(MdsNds* w)
{
    w->nds->ReleaseScreen();
}

void mds_set_mic_static(MdsNds* w, int on)
{
    w->nds->Mic.SetStaticInput(on != 0);
}

void mds_set_render(MdsNds* w, int enabled)
{
    w->nds->GPU.RenderEnabled = enabled != 0;
}

void mds_set_render_prep(MdsNds* w, int prep)
{
    auto& gpu = w->nds->GPU;
    gpu.RenderPrepOnly = prep != 0;
    w->prep = prep != 0;
    // The run after a prep run presents the frame it finishes when it
    // ends in vblank (GPU::PresentBack), so the prep run need not draw
    // the frame after its swap: all of the presented frame's lines come
    // later. Runs are about one frame long and end near where the last
    // one did; from VCount 200 a run that ended a few lines earlier still
    // ends in vblank. Otherwise the prep run draws what follows its swap,
    // as it does when frames are handed over a run later.
    gpu.PrepWholeRun = prep != 0 && gpu.PresentFinished && gpu.VCount >= 200;
    gpu.PrepSwapSeen = false;
}

void mds_set_present_finished(MdsNds* w, int on)
{
    w->nds->GPU.PresentFinished = on != 0;
}

int mds_jit_built(void)
{
#ifdef JIT_ENABLED
    return 1;
#else
    return 0;
#endif
}

int mds_jit_active(MdsNds* w)
{
    return w->nds->IsJITEnabled() ? 1 : 0;
}

void mds_set_jit(MdsNds* w, int enabled)
{
#ifdef JIT_ENABLED
    w->jit = enabled != 0;
    bool watching = w->nds->ARM9.WatchHandler || w->nds->ARM7.WatchHandler;
    w->nds->SetJITArgs(w->jit && !watching ? std::optional<JITArgs>(JITArgs()) : std::nullopt);
#else
    (void)w;
    (void)enabled;
#endif
}

void mds_set_displayed_screens(MdsNds* w, uint8_t screens)
{
    w->nds->GPU.DisplayedScreens = screens;
}

int mds_framebuffers(MdsNds* w, const uint32_t** top, const uint32_t** bottom)
{
    void* t = nullptr;
    void* b = nullptr;
    bool ok = w->nds->GPU.GetFramebuffers(&t, &b);
    *top = static_cast<const uint32_t*>(t);
    *bottom = static_cast<const uint32_t*>(b);
    return (ok && t && b) ? 1 : 0;
}

int mds_audio_read(MdsNds* w, int16_t* out, int max_frames)
{
    return w->nds->SPU.ReadOutput(out, max_frames);
}

int mds_audio_queued(MdsNds* w)
{
    return w->nds->SPU.GetOutputSize();
}

void mds_ahead_checkpoint(MdsNds* w)
{
    w->nds->SPU.CheckpointOutput();
    w->nds->SPI.GetFirmwareMem()->CheckpointWrites();
}

void mds_ahead_rewind(MdsNds* w)
{
    w->nds->SPU.RewindOutput();
    w->nds->SPI.GetFirmwareMem()->RewindWrites();
}

uint32_t mds_audio_output_state_size(MdsNds* w)
{
    return w->nds->SPU.OutputStateSize();
}

void mds_audio_output_save(MdsNds* w, uint8_t* dst)
{
    w->nds->SPU.SaveOutputState(dst);
}

void mds_audio_output_load(MdsNds* w, const uint8_t* src)
{
    w->nds->SPU.LoadOutputState(src);
}

struct MdsSustain
{
    melonDS::SPUSustain s;
};

MdsSustain* mds_sustain_new(void)
{
    return new MdsSustain();
}

void mds_sustain_free(MdsSustain* s)
{
    delete s;
}

void mds_sustain_capture(MdsNds* w, MdsSustain* s)
{
    s->s.Capture(w->nds->SPU);
}

void mds_sustain_render(MdsSustain* s, int16_t* out, int frames)
{
    s->s.Render(out, frames);
}

double mds_sustain_rate(const MdsSustain* s)
{
    return s->s.Rate();
}

uint32_t mds_sustain_held_bytes(const MdsSustain* s)
{
    return s->s.HeldBytes();
}

struct MdsStretch
{
    melonDS::SPUStretch s;
    std::vector<melonDS::s16> made;
};

MdsStretch* mds_stretch_new(void)
{
    return new MdsStretch();
}

void mds_stretch_free(MdsStretch* s)
{
    delete s;
}

int mds_stretch_start(MdsNds* w, MdsStretch* s)
{
    return s->s.Start(w->nds->SPU) ? 1 : 0;
}

int mds_stretch_advance(MdsNds* w, MdsStretch* s, double factor)
{
    s->made.clear();
    if (!s->s.Advance(w->nds->SPU, factor, s->made))
        return -1;
    return (int) (s->made.size() / 2);
}

void mds_stretch_read(const MdsStretch* s, int16_t* out)
{
    std::memcpy(out, s->made.data(), s->made.size() * sizeof(melonDS::s16));
}

void mds_stretch_copy(MdsStretch* to, const MdsStretch* from)
{
    to->s.CopyFrom(from->s);
}

int mds_stretch_in_step(MdsNds* w, const MdsStretch* s)
{
    return s->s.InStep(w->nds->SPU) ? 1 : 0;
}

double mds_stretch_console_behind(MdsNds* w, const MdsStretch* s)
{
    return s->s.ConsoleBehind(w->nds->SPU);
}

void mds_stretch_capture_sustain(MdsNds* w, const MdsStretch* s, MdsSustain* into)
{
    into->s.Capture(s->s, w->nds->SPU);
}

void mds_audio_set_host_mute(MdsNds* w, uint16_t mask)
{
    w->nds->SPU.SetHostMuteMask(mask);
}

void mds_audio_set_host_audio(MdsNds* w, int enabled)
{
    w->nds->SPU.SetHostAudio(enabled != 0);
}

void mds_set_gx_host_tag(MdsNds* w, uint8_t tag)
{
    w->nds->GPU.GPU3D.CommandHostTag = tag;
}

void mds_set_hidden_gx_host_tags(MdsNds* w, uint8_t hidden)
{
    w->nds->GPU.GPU3D.HiddenHostTags = hidden;
}

void mds_tag_held_gx(MdsNds* w, uint8_t tag)
{
    w->nds->GPU.GPU3D.TagHeldGeometry(tag);
}

uint8_t* mds_main_ram(MdsNds* w, uint32_t* mask_out)
{
    if (mask_out)
        *mask_out = w->nds->MainRAMMask;
    return w->nds->MainRAM;
}

// ---------------------------------------------------------------------
// The processors. Everything below is mirrored for the ARM7, which is
// where the platform code the game leans on actually runs — the sound
// engine, the wireless stack, the cartridge backup server — so a walk
// that has to answer *those* waits needs its feet on that side too.

uint32_t mds_arm9_read32(MdsNds* w, uint32_t addr) { return w->nds->ARM9Read32(addr); }
uint16_t mds_arm9_read16(MdsNds* w, uint32_t addr) { return w->nds->ARM9Read16(addr); }
uint8_t mds_arm9_read8(MdsNds* w, uint32_t addr) { return w->nds->ARM9Read8(addr); }
void mds_arm9_write32(MdsNds* w, uint32_t addr, uint32_t val) { w->nds->ARM9Write32(addr, val); }
void mds_arm9_write16(MdsNds* w, uint32_t addr, uint16_t val) { w->nds->ARM9Write16(addr, val); }
void mds_arm9_write8(MdsNds* w, uint32_t addr, uint8_t val) { w->nds->ARM9Write8(addr, val); }

// R[15] is the prefetch pointer, two instructions ahead of the one about
// to run. Back it off so this reports the instruction's own address —
// which is what a trap site is, so a handler asking where it is gets the
// address it registered.
static uint32_t pc_of(const melonDS::ARM& cpu)
{
    return cpu.R[15] - ((cpu.CPSR & 0x20) ? 2 : 4);
}

uint32_t mds_arm9_pc(MdsNds* w)
{
    return pc_of(w->nds->ARM9);
}

uint32_t mds_arm9_reg(MdsNds* w, uint32_t i)
{
    return i < 16 ? w->nds->ARM9.R[i] : 0;
}

void mds_arm9_set_reg(MdsNds* w, uint32_t i, uint32_t val)
{
    if (i < 16)
        w->nds->ARM9.R[i] = val;
}

int mds_arm9_thumb(MdsNds* w)
{
    return (w->nds->ARM9.CPSR & 0x20) ? 1 : 0;
}

void mds_arm9_jump(MdsNds* w, uint32_t addr)
{
    w->nds->ARM9.JumpTo(addr);
}

uint32_t mds_arm7_read32(MdsNds* w, uint32_t addr) { return w->nds->ARM7Read32(addr); }
uint16_t mds_arm7_read16(MdsNds* w, uint32_t addr) { return w->nds->ARM7Read16(addr); }
uint8_t mds_arm7_read8(MdsNds* w, uint32_t addr) { return w->nds->ARM7Read8(addr); }
void mds_arm7_write32(MdsNds* w, uint32_t addr, uint32_t val) { w->nds->ARM7Write32(addr, val); }
void mds_arm7_write16(MdsNds* w, uint32_t addr, uint16_t val) { w->nds->ARM7Write16(addr, val); }
void mds_arm7_write8(MdsNds* w, uint32_t addr, uint8_t val) { w->nds->ARM7Write8(addr, val); }

uint32_t mds_arm7_pc(MdsNds* w)
{
    return pc_of(w->nds->ARM7);
}

uint32_t mds_arm7_reg(MdsNds* w, uint32_t i)
{
    return i < 16 ? w->nds->ARM7.R[i] : 0;
}

void mds_arm7_set_reg(MdsNds* w, uint32_t i, uint32_t val)
{
    if (i < 16)
        w->nds->ARM7.R[i] = val;
}

int mds_arm7_thumb(MdsNds* w)
{
    return (w->nds->ARM7.CPSR & 0x20) ? 1 : 0;
}

void mds_arm7_jump(MdsNds* w, uint32_t addr)
{
    w->nds->ARM7.JumpTo(addr);
}

// ---------------------------------------------------------------------
// Traps and watches.

// Traps run under the JIT: a block checks the traps on its own
// instructions and the dispatch loop the one a block starts with, each
// just before the instruction, as the interpreter delivers them. The
// checks are compiled into the blocks, so installing or clearing traps
// re-forms the block cache. Where the blocks end does not depend on the
// trap set (on x86_64; see Compiler::InlineTraps), so a console with
// traps runs the same match as one without, as long as the handlers
// change nothing.
static void apply_trap_gate(MdsNds* w)
{
#ifdef JIT_ENABLED
    w->nds->JIT.ResetBlockCache();
#else
    (void)w;
#endif
}

// Watches, unlike traps, cannot run under the JIT: they live in the
// interpreter's load paths, and compiled code reads memory without going
// through them. So a watch on either processor puts the whole console
// back on the interpreter, and taking the last one off hands it back to
// the JIT. Both directions reset the block cache — the code compiled
// either side of the switch was compiled for the other regime.
static void apply_watch_gate(MdsNds* w)
{
#ifdef JIT_ENABLED
    bool watching = w->nds->ARM9.WatchHandler || w->nds->ARM7.WatchHandler;
    w->nds->SetJITArgs(w->jit && !watching ? std::optional<JITArgs>(JITArgs()) : std::nullopt);
    w->nds->JIT.ResetBlockCache();
#else
    (void)w;
#endif
}

void mds_set_traps(MdsNds* w, const uint32_t* addrs, uint32_t count, MdsTrapFn fn, void* userdata)
{
    w->nds->ARM9.SetTraps(addrs, count, reinterpret_cast<melonDS::ARM::TrapFn>(fn), userdata);
    apply_trap_gate(w);
}

void mds_set_max_slice(MdsNds* w, uint32_t cycles)
{
    w->nds->MaxSliceCycles = cycles < 16 ? 16 : (int32_t)cycles;
}

void mds_set_traps7(MdsNds* w, const uint32_t* addrs, uint32_t count, MdsTrapFn fn, void* userdata)
{
    w->nds->ARM7.SetTraps(addrs, count, reinterpret_cast<melonDS::ARM::TrapFn>(fn), userdata);
    apply_trap_gate(w);
}

void mds_set_watches(MdsNds* w, const uint32_t* addrs, uint32_t count, MdsWatchFn fn, void* userdata)
{
    w->nds->ARM9.SetWatches(addrs, count, reinterpret_cast<melonDS::ARM::WatchFn>(fn), userdata);
    apply_watch_gate(w);
}

void mds_set_watches7(MdsNds* w, const uint32_t* addrs, uint32_t count, MdsWatchFn fn, void* userdata)
{
    w->nds->ARM7.SetWatches(addrs, count, reinterpret_cast<melonDS::ARM::WatchFn>(fn), userdata);
    apply_watch_gate(w);
}

// ---------------------------------------------------------------------
// Time and state.

uint64_t mds_sys_timestamp(MdsNds* w)
{
    // SysTimestamp itself is protected; between frames the current-CPU
    // clock reading is the same value.
    return w->nds->GetSysClockCycles(0);
}

int32_t mds_state_save(MdsNds* w, uint8_t* buf, uint32_t cap, uint32_t since, uint32_t* gen_out)
{
    Savestate state(buf, cap, true);
    if (!w->memory.DoSavestate(state, since))
        return -1;
    if (gen_out)
        *gen_out = w->memory.Generation();
    return (int32_t)state.Length();
}

int32_t mds_state_load(MdsNds* w, const uint8_t* buf, uint32_t len, uint32_t since)
{
    Savestate state(const_cast<uint8_t*>(buf), len, false);
    if (!w->memory.DoSavestate(state, since))
        return 0;
    w->loads++;
    return 1;
}

uint64_t mds_state_loads(MdsNds* w)
{
    return w->loads;
}

uint32_t mds_save_read(MdsNds* w, uint8_t* out, uint32_t cap)
{
    auto* cart = w->nds->NDSCartSlot.GetCart();
    if (!cart)
        return 0;
    const u8* mem = cart->GetSaveMemory();
    u32 len = cart->GetSaveMemoryLength();
    if (!mem || !len)
        return 0;
    if (out && cap >= len)
        memcpy(out, mem, len);
    return len;
}
