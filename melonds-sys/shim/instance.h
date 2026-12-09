// What the two halves of the embedder share.
//
// `shim.cpp` is the C ABI melonds-sys calls; `platform.cpp` is the
// Platform:: implementation melonDS resolves at link time, in place of
// the Qt frontend's. Between them there is only this: what an instance
// is, and where the host's hooks live.
#ifndef MELONDS_SHIM_INSTANCE_H
#define MELONDS_SHIM_INSTANCE_H

#include "shim.h"

// Must precede every melonDS header (it de-GCCs them under MSVC).
#include "msvc_compat.h"

#include "ConsoleMemory.h"
#include "NDS.h"

struct MdsDisplay;

// One emulated DS. The core carries a pointer to this through every
// Platform call it makes as `userdata`, which is how a process-global
// hook table reaches the one host that asked for the call.
struct MdsNds
{
    // Owns the console and the record of which of its pages have moved.
    melonDS::ConsoleMemory memory;
    // The console itself, for the forwarders; `memory` outlives it.
    melonDS::NDS* nds = nullptr;
    // The embedder's pointer for this instance, handed to every hook.
    void* userdata = nullptr;
    // The display renderer, when one is on (display.cpp).
    MdsDisplay* display = nullptr;
    // Whether the embedder wants the JIT (mds_set_jit). A watch still
    // takes the console off it while one is set.
    bool jit = true;
    // Whether the run under way is a prep frame (mds_set_render_prep):
    // the display renderer's picture after it is not one anybody is shown.
    bool prep = false;
    // How many states this console has loaded (mds_state_loads).
    uint64_t loads = 0;
    // Where the frames' time went, since the last mds_take_frame_stats:
    // see there.
    uint64_t stat_run_ns = 0;
    uint64_t stat_drawn_run_ns = 0;
    uint64_t stat_present_ns = 0;
    uint64_t stat_gpu_wait_ns = 0;
    uint64_t stat_frames = 0;
    uint64_t stat_drawn = 0;
};

// A steady clock in nanoseconds, for the frame stats.
uint64_t mds_now_ns();

// The host hooks, installed once by mds_set_host_vtable.
extern MdsHostVtable g_host;

#endif // MELONDS_SHIM_INSTANCE_H
