// C ABI over the melonDS core for the Rust binding.
//
// One MdsNds is one emulated DS. Instances are independent (the core's
// only cross-instance state is thread_local) — a link of two lives in
// one process and exchanges wireless frames through the host vtable's
// MP hooks, which receive the per-instance `userdata` passed to
// mds_nds_new. All hooks are process-global function pointers; install
// them once before creating any instance.
#ifndef MELONDS_SHIM_H
#define MELONDS_SHIM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MdsNds MdsNds;
typedef struct MdsSustain MdsSustain;
typedef struct MdsStretch MdsStretch;

// Wireless + save hooks into the embedder. Any pointer may be null:
// null MP hooks behave as empty airwaves (sends succeed into the void,
// receives report nothing), a null write_save drops save writes, a null
// log goes to stderr. MP semantics mirror melonDS Platform::MP_*:
// timestamps are the sender's emulated wifi microsecond clock, receives
// return the packet length (0 = nothing available, -1 = not connected),
// recv_replies returns the aid bitmask of replies written.
typedef struct MdsHostVtable {
    void (*log)(int level, const char* msg);
    void (*write_save)(void* userdata, const uint8_t* data, uint32_t len, uint32_t writeoffset, uint32_t writelen);
    void (*signal_stop)(void* userdata, int reason);

    void (*mp_begin)(void* userdata);
    void (*mp_end)(void* userdata);
    int (*mp_send_packet)(void* userdata, const uint8_t* data, int len, uint64_t timestamp);
    int (*mp_recv_packet)(void* userdata, uint8_t* data, uint64_t now, uint64_t* timestamp);
    int (*mp_send_cmd)(void* userdata, const uint8_t* data, int len, uint64_t timestamp);
    int (*mp_send_reply)(void* userdata, const uint8_t* data, int len, uint64_t timestamp, uint16_t aid);
    int (*mp_send_ack)(void* userdata, const uint8_t* data, int len, uint64_t timestamp);
    int (*mp_recv_host_packet)(void* userdata, uint8_t* data, uint64_t now, uint64_t* timestamp);
    uint16_t (*mp_recv_replies)(void* userdata, uint8_t* data, uint64_t now, uint64_t timestamp, uint16_t aidmask);
    // The instance's wifi clock advanced through `now`: every future MP
    // send from it is strictly later than `now`.
    void (*mp_clock)(void* userdata, uint64_t now);
} MdsHostVtable;

// Install the process-global host hooks. Copies the struct.
void mds_set_host_vtable(const MdsHostVtable* vt);

// Build a DS with FreeBIOS + generated firmware (MAC uniquified by
// instance_id the same way melonDS's frontend does), interpreter CPU,
// non-threaded software renderer, and the given retail cart. `save` may
// be null for a blank save. Returns null on cart parse failure.
MdsNds* mds_nds_new(const uint8_t* rom, uint32_t rom_len, const uint8_t* save, uint32_t save_len, int instance_id,
                    void* userdata);
// Same as mds_nds_new, with a generated firmware favorite color (0–15).
// Pass -1 for the generated default. An invalid color returns null.
MdsNds* mds_nds_new_with_firmware_color(const uint8_t* rom, uint32_t rom_len, const uint8_t* save, uint32_t save_len,
                                        int instance_id, void* userdata, int firmware_color);
void mds_nds_free(MdsNds* nds);

// Pin the cart RTC. Call before mds_boot.
void mds_rtc_set(MdsNds* nds, int year, int month, int day, int hour, int minute, int second);

// Reset and direct-boot the cart (skips the DS menu; required with
// FreeBIOS). The emulator is running after this returns.
void mds_boot(MdsNds* nds);

// Run one video frame. Returns the number of scanlines emulated (0 if
// the core is stopped).
uint32_t mds_run_frame(MdsNds* nds);

// Active-high key bits, matching the DS KEYINPUT/KEYXY layout:
// 0=A 1=B 2=Select 3=Start 4=Right 5=Left 6=Up 7=Down 8=R 9=L 10=X 11=Y.
void mds_set_keys(MdsNds* nds, uint32_t keys);
void mds_touch(MdsNds* nds, uint16_t x, uint16_t y);
void mds_release_screen(MdsNds* nds);

// Hold full-scale white noise on the microphone. This build's Platform
// hooks have no host mic behind them, so this is the only mic input a
// console here can get — and it is an input like the keys above, set
// per frame and carried by whoever replays the frame.
void mds_set_mic_static(MdsNds* nds, int on);

// Toggle framebuffer production for this console. Off saves the 2D
// compositing cost for a console nobody displays; emulation (including
// display capture into VRAM) is bit-identical either way.
void mds_set_render(MdsNds* nds, int enabled);
// With rendering on: whether this frame is only the one before a shown
// frame (a rollback's re-run of it), so it draws the 3D the shown frame
// will display and none of its own 2D. Presentation only, like
// mds_set_render.
void mds_set_render_prep(MdsNds* nds, int prep);
// Which frame a run that ends in vblank hands over: nonzero (the
// default) the one it just finished, 0 the one before it, a run later
// (GPU::PresentFinished). Set before the run, and before
// mds_set_render_prep for a prep run, which draws more of its frame for
// the later choice. Presentation only, like mds_set_render; not saved.
void mds_set_present_finished(MdsNds* nds, int on);
// Whether this build has the JIT at all (1) or only the interpreter (0).
int mds_jit_built(void);
// Run the console on the JIT (1, the default where it is built) or the
// interpreter (0). The two time the CPUs differently, so a console is a
// function of its inputs only for one choice: make it before the first
// frame and keep it. Without the JIT built in this does nothing.
void mds_set_jit(MdsNds* nds, int enabled);
// Whether the console is running on the JIT right now (1) or on the
// interpreter (0), for a host's diagnostics.
int mds_jit_active(MdsNds* nds);
// Which framebuffers the host shows: bit 0 top, bit 1 bottom. An engine
// whose screen is not shown does not compose it.
void mds_set_displayed_screens(MdsNds* nds, uint8_t screens);

// Borrow the current front framebuffers, 256x192 unpacked BGR666 each:
// 0xXXBBGGRR, with each color in the low six bits of its byte lane.
// Valid until the next mds_run_frame / mds_state_load. Returns 0 and
// nulls both on failure (no frame rendered yet).
int mds_framebuffers(MdsNds* nds, const uint32_t** top, const uint32_t** bottom);

// The display renderer (display.cpp): melonDS's OpenGL renderer drawing
// this console's picture at a higher resolution, display-only — nothing
// it does reaches the emulation. kind 0 turns it off (the software
// renderer's frames are all there is), 1 is OpenGL classic, 2 compute.
// scale is the internal resolution, 1 to 16. Returns 0 where it can't be
// had (no OpenGL renderer in this build, no OpenGL 3.2 / 4.3 driver).
int mds_set_display_renderer(MdsNds* nds, int kind, int scale, int hires_coordinates, int better_polygons);
// The display renderer's last frame: RGBA8, both screens side by side
// (top on the left), 512*scale x 192*scale. Null before its first frame.
// Valid until the next mds_run_frame.
const uint8_t* mds_display_frame(MdsNds* nds, uint32_t* width, uint32_t* height);
// Bytes a display renderer frame takes at the current settings; 0 with
// no display renderer.
size_t mds_display_needed(MdsNds* nds);
// Read frames back at scale (1 to the internal resolution; 0, or above
// it, is the internal resolution): the GPU shrinks the picture first, so
// a window showing the screens smaller than they are drawn gets them at
// the size it shows, for a fraction of the copying. Takes effect from the
// next frame drawn.
void mds_display_set_output_scale(MdsNds* nds, int scale);
// Whether frames run at the pace they are watched (the default): then
// a frame's readback waits for the frame before it, so at most one frame
// of GPU work is queued and a window drawing on the same GPU never waits
// behind several. Off for frames run as fast as they go (a catch-up, a
// seek): the GPU work then queues up to the readback ring's depth.
void mds_display_set_paced(MdsNds* nds, int paced);
// Where the next finished readback goes instead of the display renderer's
// own frame: the caller's buffer of len bytes, used once (by the first
// readback collected after this call) and only if big enough. Null to
// stop. The buffer must stay put until mds_display_take says it was used
// or a null target is set.
void mds_display_set_target(MdsNds* nds, uint8_t* target, size_t len);
// What the readbacks collected since the last call left: 0 nothing new,
// 1 a new frame, last written to the target, 2 a new frame, last written
// to the renderer's own frame (mds_display_frame). With the frame's size.
int mds_display_take(MdsNds* nds, uint32_t* width, uint32_t* height);
// Shared images: memory the host's graphics API allocated and exported
// (Win32 handles of dedicated, optimal-tiling RGBA8 images of
// width x height, mem_size bytes each), to draw frames into on the GPU
// instead of reading them back. Imported at the next frame; no handles
// (count 0) drops them. The handles stay the caller's.
int mds_display_share(MdsNds* nds, const uint64_t* handles, int count, uint64_t mem_size, uint32_t width,
                      uint32_t height, int srgb);
// 0 none, 1 waiting to be imported, 2 in use, -1 failed (frames are read
// back).
int mds_display_share_state(MdsNds* nds);
// The slot the next frame is drawn into (-1: read it back). Used once:
// a frame drawn into it clears it, and mds_display_take then returns 3
// with the slot in mds_display_share_written, whole on the GPU.
void mds_display_share_target(MdsNds* nds, int slot);
int mds_display_share_written(MdsNds* nds);

// Drain up to max_frames stereo sample pairs into out (interleaved L/R,
// so out must hold 2*max_frames i16). Returns pairs written.
int mds_audio_read(MdsNds* nds, int16_t* out, int max_frames);
// Sample frames the SPU is currently holding for the frontend.
int mds_audio_queued(MdsNds* nds);
void mds_ahead_checkpoint(MdsNds* nds);
void mds_ahead_rewind(MdsNds* nds);
uint32_t mds_audio_output_state_size(MdsNds* nds);
void mds_audio_output_save(MdsNds* nds, uint8_t* dst);
void mds_audio_output_load(MdsNds* nds, const uint8_t* src);
MdsSustain* mds_sustain_new(void);
void mds_sustain_free(MdsSustain* s);
void mds_sustain_capture(MdsNds* nds, MdsSustain* s);
void mds_sustain_render(MdsSustain* s, int16_t* out, int frames);
double mds_sustain_rate(const MdsSustain* s);
uint32_t mds_sustain_held_bytes(const MdsSustain* s);
// A console's sound at another speed, its notes longer or shorter at
// their own pitch. start: go on from where the console's sound is now (0
// if it can't). advance: the sound of what it ran since, factor times as
// long, held for mds_stretch_read; its frames, or -1 if it can't be made
// (start again).
MdsStretch* mds_stretch_new(void);
void mds_stretch_free(MdsStretch* s);
int mds_stretch_start(MdsNds* nds, MdsStretch* s);
int mds_stretch_advance(MdsNds* nds, MdsStretch* s, double factor);
void mds_stretch_read(const MdsStretch* s, int16_t* out);
void mds_stretch_copy(MdsStretch* to, const MdsStretch* from);
int mds_stretch_in_step(MdsNds* nds, const MdsStretch* s);
double mds_stretch_console_behind(MdsNds* nds, const MdsStretch* s);
void mds_stretch_capture_sustain(MdsNds* nds, const MdsStretch* s, MdsSustain* into);
// Sound channels (bit n = channel n) left out of the audio the frontend
// reads, and of nothing else: host state, not saved.
void mds_audio_set_host_mute(MdsNds* nds, uint16_t mask);
// 0: make no audio for the frontend at all (mds_audio_read finds
// nothing), for a console nobody can ever listen to; nonzero (the
// default) puts it back, from silence. Only the frontend's sound: the
// console's work, capture and savestates are the same either way. Host
// state, not saved.
void mds_audio_set_host_audio(MdsNds* nds, int enabled);
// A host tag on the geometry commands the console takes in while tag is
// nonzero, carried to the polygons they begin; polygons whose tag shares
// a bit with hidden are left out of what is drawn, and of nothing else.
// Host state, not saved.
void mds_set_gx_host_tag(MdsNds* nds, uint8_t tag);
void mds_set_hidden_gx_host_tags(MdsNds* nds, uint8_t hidden);
// Tag every polygon and queued geometry command the console holds now
// with tag (after a state load, whose geometry came untagged), and the
// commands sent from now until mds_set_gx_host_tag sets another; drop
// the polygons of the picture already set up for drawing if tag is
// hidden. The console's work is unchanged.
void mds_tag_held_gx(MdsNds* nds, uint8_t tag);

// Direct main-RAM aperture (4 MB in DS mode, mask 0x3FFFFF).
uint8_t* mds_main_ram(MdsNds* nds, uint32_t* mask_out);

// Bus accessors (IO/VRAM included), ARM9-visible address space. Writes
// go through the bus so JIT/dirty tracking stays coherent.
uint32_t mds_arm9_read32(MdsNds* nds, uint32_t addr);
uint16_t mds_arm9_read16(MdsNds* nds, uint32_t addr);
uint8_t mds_arm9_read8(MdsNds* nds, uint32_t addr);
void mds_arm9_write32(MdsNds* nds, uint32_t addr, uint32_t val);
void mds_arm9_write16(MdsNds* nds, uint32_t addr, uint16_t val);
void mds_arm9_write8(MdsNds* nds, uint32_t addr, uint8_t val);

// The address of the instruction the ARM9 is about to execute — for
// trap-anchor scouting, and what a trap handler sees as its site.
uint32_t mds_arm9_pc(MdsNds* nds);

// One ARM9 general register, 0-15 (15 is the raw prefetch pointer, not
// the instruction address — see mds_arm9_pc). Reading r4 inside a trap
// is how a handler finds the object the trapped function was working
// on, which is what lets it write the selection an organic confirm
// would have read.
uint32_t mds_arm9_reg(MdsNds* nds, uint32_t i);
void mds_arm9_set_reg(MdsNds* nds, uint32_t i, uint32_t val);

// Whether the ARM9 is executing Thumb — which is what decides bit 0 of
// a mds_arm9_jump target.
int mds_arm9_thumb(MdsNds* nds);

// Redirect the ARM9. `addr` is an interworking address: bit 0 set means
// Thumb, exactly as BX reads it. Called from inside a trap handler this
// replaces the trapped instruction with a jump; called outside one it
// takes effect immediately, mid-frame.
void mds_arm9_jump(MdsNds* nds, uint32_t addr);

// Fire `fn` just before the ARM9 executes any of `count` addresses.
// Handlers may read and write memory and may mds_arm9_jump. The address
// the handler receives is authoritative: the core filters cheaply and
// may pass an address that was never registered, so dispatch on it
// exactly. Passing count 0 removes the traps. Not saved in savestates:
// what the host installs now survives a state load, which is what
// rollback re-simulation wants.
typedef void (*MdsTrapFn)(void* userdata, uint32_t addr);
void mds_set_traps(MdsNds* nds, const uint32_t* addrs, uint32_t count, MdsTrapFn fn, void* userdata);

// The ARM7 mirror of the mds_arm9_* surface, same contracts throughout.
// The platform code the game leans on — sound, wireless, the cartridge
// backup server — runs on this processor, so a walk that must answer
// those waits needs traps here too. Traps on either CPU run under the
// JIT: trapped addresses become block boundaries, checked at dispatch.
uint32_t mds_arm7_read32(MdsNds* nds, uint32_t addr);
uint16_t mds_arm7_read16(MdsNds* nds, uint32_t addr);
uint8_t mds_arm7_read8(MdsNds* nds, uint32_t addr);
void mds_arm7_write32(MdsNds* nds, uint32_t addr, uint32_t val);
void mds_arm7_write16(MdsNds* nds, uint32_t addr, uint16_t val);
void mds_arm7_write8(MdsNds* nds, uint32_t addr, uint8_t val);
uint32_t mds_arm7_pc(MdsNds* nds);
uint32_t mds_arm7_reg(MdsNds* nds, uint32_t i);
void mds_arm7_set_reg(MdsNds* nds, uint32_t i, uint32_t val);
int mds_arm7_thumb(MdsNds* nds);
void mds_arm7_jump(MdsNds* nds, uint32_t addr);
// The longest ARM9 slice ahead of the ARM7, in system cycles (256 by
// default; not saved in savestates).
void mds_set_max_slice(MdsNds* nds, uint32_t cycles);
void mds_set_traps7(MdsNds* nds, const uint32_t* addrs, uint32_t count, MdsTrapFn fn, void* userdata);

// Fire `fn` when either processor READS any of `count` data addresses —
// the question a trap cannot answer. A trap finds code by its address;
// a watch finds it by what it touches, which is the only way left when
// a variable is read without anything branching on it (nothing for a
// coverage diff to see) through a computed address (nothing for a
// search of the binary to find).
//
// The handler fires from inside the load, before the value reaches its
// register, so mds_armX_pc names the reading instruction and the
// registers are that instruction's. Observation only — do NOT jump from
// a watch handler, the interrupted load still has to complete. Address
// filtering is the same deal as the traps': cheap and approximate in
// the core, exact on the host. Byte reads report their own address;
// wider ones report the aligned address the load goes to, so watch the
// word a field sits in, not just the field.
//
// Arming a watch takes the console OFF THE JIT for as long as any watch
// is installed, because compiled code reads memory without asking. That
// costs a large multiple of the emulator's speed and shifts emulated
// timing, so this is an instrument for scouting a single run, never
// something to leave in a session.
typedef void (*MdsWatchFn)(void* userdata, uint32_t addr);
void mds_set_watches(MdsNds* nds, const uint32_t* addrs, uint32_t count, MdsWatchFn fn, void* userdata);
void mds_set_watches7(MdsNds* nds, const uint32_t* addrs, uint32_t count, MdsWatchFn fn, void* userdata);

// Emulated system-clock cycle count (33.513982 MHz domain) — the
// lockstep coordinator's notion of instance progress.
uint64_t mds_sys_timestamp(MdsNds* nds);

// Savestate round-trip, in memory. mds_state_save returns the number of
// bytes written, or -1 if cap was too small (call again with a bigger
// buffer). mds_state_load returns 1 on success.
//
// `since` names the generation whose state the buffer already holds, so
// that only the pages written after it are moved; 0 means move
// everything, which is right for any buffer this console did not fill
// itself. `mds_state_save` reports the generation its buffer now holds
// through `gen_out` (0 when this console tracks no pages). See
// melonDS's ConsoleMemory for what a generation is.
int32_t mds_state_save(MdsNds* nds, uint8_t* buf, uint32_t cap, uint32_t since, uint32_t* gen_out);
int32_t mds_state_load(MdsNds* nds, const uint8_t* buf, uint32_t len, uint32_t since);
// States loaded so far (mds_state_load successes), from 0 at creation:
// host code that keeps state beside the console's sees a jump by it.
uint64_t mds_state_loads(MdsNds* nds);

// Where this console's frames spent their time since the last call,
// which starts the counts over: out[0] frames run, out[1] their time in
// the core (ns); out[2] of them drawn, out[3] the drawn ones' time in
// the core (emulation, the 2D drawing and handing the 3D to the GPU),
// out[4] their time presenting after it (the display renderer's
// composing and hand-over to the window), out[5] the part of that
// spent waiting for the GPU to finish. `out` holds 6.
void mds_take_frame_stats(MdsNds* nds, uint64_t* out);

// Copy of the cart's current save memory. Returns length (0 if none);
// out may be null to query the length.
uint32_t mds_save_read(MdsNds* nds, uint8_t* out, uint32_t cap);

#ifdef __cplusplus
}
#endif

#endif
