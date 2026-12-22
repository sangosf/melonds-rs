//! Safe bindings to the melonDS core, shaped for tango-style embedding:
//! instances are independent values, all I/O is in-memory, and the
//! wireless airwaves are whatever the host's [`Mp`] implementation says
//! they are — which is what makes a deterministic in-process link (and
//! therefore rollback over it) possible at all.
//!
//! Each instance carries its own [`Host`] — the callbacks for its save
//! writes and its wireless airwaves — handed over at [`Nds::new`] and
//! owned by the instance, the way its trap table is. The core's
//! platform layer is still link-time global underneath, but its
//! `userdata` pointer is per instance, so nothing above the FFI shim
//! is: even the core's log callback — the one that carries no instance
//! — just routes through the `log` crate, leaving nothing to register.

/// Active-high key bits, DS KEYINPUT/KEYXY layout.
pub mod keys {
    pub const A: u32 = 1 << 0;
    pub const B: u32 = 1 << 1;
    pub const SELECT: u32 = 1 << 2;
    pub const START: u32 = 1 << 3;
    pub const RIGHT: u32 = 1 << 4;
    pub const LEFT: u32 = 1 << 5;
    pub const UP: u32 = 1 << 6;
    pub const DOWN: u32 = 1 << 7;
    pub const R: u32 = 1 << 8;
    pub const L: u32 = 1 << 9;
    pub const X: u32 = 1 << 10;
    pub const Y: u32 = 1 << 11;
}

/// Screen dimensions of one DS screen, in pixels.
pub const SCREEN_WIDTH: usize = 256;
pub const SCREEN_HEIGHT: usize = 192;

/// Where a console's frames spent their time ([`Nds::take_frame_stats`]).
#[derive(Clone, Copy, Debug, Default)]
pub struct FrameStats {
    /// Frames run, and their time in the core.
    pub frames: u64,
    pub run_ns: u64,
    /// Of them, frames drawn, and the drawn ones' time in the core
    /// (emulation, the 2D drawing, handing the 3D to the GPU).
    pub drawn: u64,
    pub drawn_run_ns: u64,
    /// The drawn ones' time presenting after the core (the display
    /// renderer's composing and hand-over to the window), and the part of
    /// it spent waiting for the GPU to finish.
    pub present_ns: u64,
    pub gpu_wait_ns: u64,
}

/// One pixel from the DS's completed display compositor, before a host
/// expands its six-bit color channels for an ordinary eight-bit surface.
///
/// melonDS stores this *unpacked* BGR666 value in a 32-bit word as
/// `0xXXBBGGRR`. Each color occupies the low six bits of its byte lane;
/// the remaining bits, including `XX`, carry no color information.
#[repr(transparent)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub struct UnpackedBgr666(u32);

impl UnpackedBgr666 {
    /// Interpret a compositor word in melonDS's `0xXXBBGGRR` layout.
    pub const fn from_raw(raw: u32) -> Self {
        Self(raw)
    }

    /// The complete word supplied by melonDS, including non-color bits.
    pub const fn raw(self) -> u32 {
        self.0
    }

    /// The native six-bit red component (`0..=63`).
    pub const fn red(self) -> u8 {
        (self.0 & 0x3f) as u8
    }

    /// The native six-bit green component (`0..=63`).
    pub const fn green(self) -> u8 {
        ((self.0 >> 8) & 0x3f) as u8
    }

    /// The native six-bit blue component (`0..=63`).
    pub const fn blue(self) -> u8 {
        ((self.0 >> 16) & 0x3f) as u8
    }
}

/// An exact audio clock, in samples per second.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct AudioSampleRate {
    pub numerator: u32,
    pub denominator: u32,
}

impl AudioSampleRate {
    pub const fn new(numerator: u32, denominator: u32) -> Self {
        Self { numerator, denominator }
    }

    /// The clock in floating-point Hz, for playback APIs that require it.
    pub const fn as_f64(self) -> f64 {
        self.numerator as f64 / self.denominator as f64
    }
}

/// The original DS SPU's native output rate.
///
/// Its 33,513,982 Hz master clock advances one stereo sample every
/// 1,024 cycles. The ratio stays intact so a caller needing exact media
/// timing never has to recover it from a floating-point quotient.
pub const AUDIO_SAMPLE_RATE: AudioSampleRate = AudioSampleRate::new(33_513_982, 1_024);

/// One instance's half of the platform: save persistence and the
/// wireless airwaves, owned by the [`Nds`] it answers for — handed over
/// at [`Nds::new`] and dropped with the instance, so there is no
/// registration to keep in sync and no callback that can outlive what
/// it routes to. The defaults are a console with nothing attached:
/// sends vanish (claiming success), receives report not-connected.
///
/// MP semantics mirror melonDS `Platform::MP_*`: `timestamp` is the
/// sender's emulated wifi microsecond clock; receive methods fill `data`
/// (up to 2048 bytes) and return the packet length, `0` for nothing
/// available, or `None` for not-connected; `recv_replies` writes each
/// responding client's reply at `aid * 1024` into `data` and returns the
/// bitmask of aids that replied.
#[allow(unused_variables)]
pub trait Host: Send {
    fn write_save(&self, data: &[u8], writeoffset: u32, writelen: u32) {}
    fn signal_stop(&self, reason: i32) {}

    fn mp_begin(&self) {}
    fn mp_end(&self) {}
    fn mp_send_packet(&self, data: &[u8], timestamp: u64) -> i32 {
        data.len() as i32
    }
    fn mp_recv_packet(&self, data: &mut [u8], now: u64, timestamp: &mut u64) -> Option<i32> {
        Some(0)
    }
    fn mp_send_cmd(&self, data: &[u8], timestamp: u64) -> i32 {
        data.len() as i32
    }
    fn mp_send_reply(&self, data: &[u8], timestamp: u64, aid: u16) -> i32 {
        data.len() as i32
    }
    fn mp_send_ack(&self, data: &[u8], timestamp: u64) -> i32 {
        data.len() as i32
    }
    fn mp_recv_host_packet(&self, data: &mut [u8], now: u64, timestamp: &mut u64) -> Option<i32> {
        None
    }
    fn mp_recv_replies(&self, data: &mut [u8], now: u64, timestamp: u64, aidmask: u16) -> u16 {
        0
    }

    /// The instance's wifi clock advanced through `now`; every MP frame
    /// it sends from here on is stamped strictly later. Receives also
    /// carry their own `now` — together these let a host gate frame
    /// delivery on emulated time alone, so the two consoles of a pair
    /// can run concurrently without losing determinism.
    fn mp_clock(&self, now: u64) {}
}

/// Receive buffers are sized for the biggest frame the wifi hardware
/// moves (see melonDS `kMaxFrameSize` = 0x948); recv_replies packs up to
/// 16 aid slots of 1024 bytes.
const RECV_BUF: usize = 16 * 1024;

/// The instance's own [`Host`], back out of the `userdata` pointer the
/// core threads through every platform call. The pointee is the boxed
/// trait object [`Nds::new`] parked in the instance, alive for as long
/// as the instance is — and the core only calls while inside an `mds_*`
/// entry point on that instance.
unsafe fn host_of<'a>(userdata: *mut std::ffi::c_void) -> &'a dyn Host {
    &**(userdata as *const Box<dyn Host>)
}

/// The core's log lines, routed through the `log` crate under target
/// `melonds`. The one platform callback that isn't a [`Host`] method:
/// it carries no instance, because melonDS logs from before any
/// instance exists.
unsafe extern "C" fn host_log(level: i32, msg: *const std::ffi::c_char) {
    // melonDS Platform::LogLevel: Debug=0, Info=1, Warn=2, Error=3.
    let level = match level {
        0 => log::Level::Debug,
        1 => log::Level::Info,
        2 => log::Level::Warn,
        _ => log::Level::Error,
    };
    if !log::log_enabled!(level) {
        return;
    }
    let msg = std::ffi::CStr::from_ptr(msg).to_string_lossy();
    log::log!(level, "{}", msg.trim_end());
}

unsafe extern "C" fn host_write_save(
    userdata: *mut std::ffi::c_void,
    data: *const u8,
    len: u32,
    writeoffset: u32,
    writelen: u32,
) {
    let data = std::slice::from_raw_parts(data, len as usize);
    host_of(userdata).write_save(data, writeoffset, writelen);
}

unsafe extern "C" fn host_signal_stop(userdata: *mut std::ffi::c_void, reason: i32) {
    host_of(userdata).signal_stop(reason);
}

unsafe extern "C" fn host_mp_begin(userdata: *mut std::ffi::c_void) {
    host_of(userdata).mp_begin();
}

unsafe extern "C" fn host_mp_end(userdata: *mut std::ffi::c_void) {
    host_of(userdata).mp_end();
}

unsafe extern "C" fn host_mp_send_packet(
    userdata: *mut std::ffi::c_void,
    data: *const u8,
    len: i32,
    timestamp: u64,
) -> i32 {
    let data = std::slice::from_raw_parts(data, len as usize);
    host_of(userdata).mp_send_packet(data, timestamp)
}

unsafe extern "C" fn host_mp_recv_packet(
    userdata: *mut std::ffi::c_void,
    data: *mut u8,
    now: u64,
    timestamp: *mut u64,
) -> i32 {
    let data = std::slice::from_raw_parts_mut(data, RECV_BUF);
    let mut ts = 0u64;
    let r = host_of(userdata).mp_recv_packet(data, now, &mut ts).unwrap_or(0);
    if !timestamp.is_null() {
        *timestamp = ts;
    }
    r
}

unsafe extern "C" fn host_mp_send_cmd(
    userdata: *mut std::ffi::c_void,
    data: *const u8,
    len: i32,
    timestamp: u64,
) -> i32 {
    let data = std::slice::from_raw_parts(data, len as usize);
    host_of(userdata).mp_send_cmd(data, timestamp)
}

unsafe extern "C" fn host_mp_send_reply(
    userdata: *mut std::ffi::c_void,
    data: *const u8,
    len: i32,
    timestamp: u64,
    aid: u16,
) -> i32 {
    let data = std::slice::from_raw_parts(data, len as usize);
    host_of(userdata).mp_send_reply(data, timestamp, aid)
}

unsafe extern "C" fn host_mp_send_ack(
    userdata: *mut std::ffi::c_void,
    data: *const u8,
    len: i32,
    timestamp: u64,
) -> i32 {
    let data = std::slice::from_raw_parts(data, len as usize);
    host_of(userdata).mp_send_ack(data, timestamp)
}

unsafe extern "C" fn host_mp_recv_host_packet(
    userdata: *mut std::ffi::c_void,
    data: *mut u8,
    now: u64,
    timestamp: *mut u64,
) -> i32 {
    let data = std::slice::from_raw_parts_mut(data, RECV_BUF);
    let mut ts = 0u64;
    let r = host_of(userdata).mp_recv_host_packet(data, now, &mut ts).unwrap_or(-1);
    if !timestamp.is_null() {
        *timestamp = ts;
    }
    r
}

unsafe extern "C" fn host_mp_recv_replies(
    userdata: *mut std::ffi::c_void,
    data: *mut u8,
    now: u64,
    timestamp: u64,
    aidmask: u16,
) -> u16 {
    let data = std::slice::from_raw_parts_mut(data, RECV_BUF);
    host_of(userdata).mp_recv_replies(data, now, timestamp, aidmask)
}

unsafe extern "C" fn host_mp_clock(userdata: *mut std::ffi::c_void, now: u64) {
    host_of(userdata).mp_clock(now);
}

static VTABLE: melonds_sys::MdsHostVtable = melonds_sys::MdsHostVtable {
    log: Some(host_log),
    write_save: Some(host_write_save),
    signal_stop: Some(host_signal_stop),
    mp_begin: Some(host_mp_begin),
    mp_end: Some(host_mp_end),
    mp_send_packet: Some(host_mp_send_packet),
    mp_recv_packet: Some(host_mp_recv_packet),
    mp_send_cmd: Some(host_mp_send_cmd),
    mp_send_reply: Some(host_mp_send_reply),
    mp_send_ack: Some(host_mp_send_ack),
    mp_recv_host_packet: Some(host_mp_recv_host_packet),
    mp_recv_replies: Some(host_mp_recv_replies),
    mp_clock: Some(host_mp_clock),
};

/// See [`Nds::savestate_redos`].
static SAVESTATE_REDOS: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(0);

/// Where a savestate buffer's contents came from: the console that
/// filled it and the point in that console's history it holds.
///
/// A rollback session captures into a buffer it filled before and
/// restores out of one it filled itself, so both sides of those copies
/// already agree about nearly every page. Handing the tag back says
/// which state the buffer holds, and only the pages the console has
/// written since then are moved. The default tag matches no console, so
/// a buffer read off disk or filled by another instance moves whole —
/// which is the only safe answer for one.
#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub struct StateGen {
    /// Which `Nds`, so a foreign buffer can never be believed.
    epoch: u64,
    /// That console's generation counter when the buffer was filled.
    /// Zero disables the shortcut.
    gen: u32,
    /// The length that generation serialized to. A state whose layout
    /// moved would put the pages at different offsets, so the tag only
    /// applies to a buffer of the same size.
    len: usize,
}

/// Successive `Nds` instances, so one console's generations are never
/// read as another's.
static STATE_EPOCH: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(1);

/// Which renderer draws a console's picture for display
/// ([`Nds::set_display_renderer`]), as melonDS offers them.
#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub enum DisplayRendererKind {
    /// The software renderer's own frames, at native resolution.
    #[default]
    Software,
    /// OpenGL (classic).
    OpenGl,
    /// OpenGL (compute shader).
    OpenGlCompute,
}

/// A display renderer and its melonDS settings.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct DisplayRenderer {
    pub kind: DisplayRendererKind,
    /// Internal resolution, 1 to 16 times native.
    pub scale: u8,
    /// Compute renderer: "use high resolution coordinates".
    pub hires_coordinates: bool,
    /// Classic renderer: "improved polygon splitting".
    pub better_polygons: bool,
}

impl Default for DisplayRenderer {
    fn default() -> Self {
        Self {
            kind: DisplayRendererKind::Software,
            scale: 1,
            hires_coordinates: true,
            better_polygons: false,
        }
    }
}

/// One emulated DS.
pub struct Nds {
    ptr: *mut melonds_sys::MdsNds,
    state_buf_hint: usize,
    /// This instance's tag for [`StateGen`].
    state_epoch: u64,
    /// The instance's [`Host`], double-boxed so the core's `userdata`
    /// can be a thin pointer to it. Kept alive for as long as the core
    /// holds that pointer — the same lifetime contract as the trap
    /// tables. `None` only on the borrowed wrapper a trap handler gets.
    ///
    /// Underscored because it is never read: the core reaches the host
    /// through `userdata`, not through here, so this field exists only
    /// to own the allocation and to drop it after [`Drop`] has freed the
    /// instance.
    _host: Option<Box<Box<dyn Host>>>,
    /// Kept alive for as long as the core holds a pointer to it; see
    /// [`Nds::set_traps`].
    traps: Option<Box<TrapTable>>,
    /// The ARM7's table, same lifetime contract; see [`Nds::set_traps7`].
    traps7: Option<Box<TrapTable>>,
    /// The data-read watch tables, same lifetime contract; see
    /// [`Nds::set_watches`]. Watches dispatch through the trap
    /// trampoline — a handler keyed by address is the same job either
    /// way — so they carry the same table type.
    watches: Option<Box<TrapTable>>,
    watches7: Option<Box<TrapTable>>,
    /// The display renderer's frames, held on this side (see
    /// [`DisplayFrames`]).
    display: DisplayFrames,
}

/// The display renderer's frames, in buffers this side owns: each frame
/// run lends the core the next one to read the GPU's picture straight
/// into, so a frame costs one copy out of the GPU's memory, and the
/// newest is shared ([`Nds::display_frame_shared`]) rather than copied
/// again.
#[derive(Default)]
struct DisplayFrames {
    /// The newest frame: width, height, RGBA8.
    current: Option<(u32, u32, std::sync::Arc<Vec<u8>>)>,
    /// The buffer lent to the core for the next frame.
    next: Vec<u8>,
    /// Earlier frames, reused once nobody else holds them.
    retired: Vec<std::sync::Arc<Vec<u8>>>,
    /// The settings the renderer has, while it has some.
    applied: Option<DisplayRenderer>,
    /// Shared images were given (see [`Nds::set_display_share`]).
    share: bool,
    /// The image the last frame went into, until taken.
    share_written: Option<usize>,
    /// A frame was read back since last asked.
    read_back: bool,
    /// Fresh frames still to come out (into a buffer or a shared image)
    /// before the last one is the picture as it is drawn now: one after a
    /// change of settings (the core lets out only frames drawn with the
    /// settings it has, once they have settled), four after a dark spell
    /// (see [`Nds::set_render`]).
    unsettled: u8,
    /// Rendering is off ([`Nds::set_render`]).
    dark: bool,
}

impl DisplayFrames {
    /// Frames kept for reuse; past that a buffer is just dropped. The
    /// host holds a frame or two for a while (its window, its own last
    /// frame), so a few are kept to always have one free.
    const RETIRED_KEPT: usize = 4;

    /// `pixels` (`width` x `height`) is the newest frame now.
    fn publish(&mut self, width: u32, height: u32, mut pixels: Vec<u8>) {
        pixels.truncate(width as usize * height as usize * 4);
        if let Some((_, _, old)) = self.current.replace((width, height, std::sync::Arc::new(pixels))) {
            self.retired.push(old);
        }
        while self.retired.len() > Self::RETIRED_KEPT {
            self.retired.remove(0);
        }
    }

    /// A buffer nobody else holds, or an empty one.
    fn spare(&mut self) -> Vec<u8> {
        match self.retired.iter().position(|b| std::sync::Arc::strong_count(b) == 1) {
            Some(i) => std::sync::Arc::try_unwrap(self.retired.swap_remove(i)).unwrap_or_default(),
            None => Vec::new(),
        }
    }
}

/// What a trap trampoline needs: the handlers, by address, and a way
/// back to the instance so a handler can be handed one.
struct TrapTable {
    handlers: std::collections::HashMap<u32, Box<dyn FnMut(&mut Nds)>, AddrHash>,
    ptr: *mut melonds_sys::MdsNds,
}

/// The trap table's hasher (FxHash's multiply). The keys are a handful
/// of code addresses the host picked, so SipHash's flood resistance buys
/// nothing on a lookup that runs at every trapped block. The multiply
/// spreads the address over the word and the rotate brings its mixed
/// middle down to the low bits the table indexes by (an aligned
/// address's own low bits are always 0) and up to the top bits it tags
/// entries with. Only lookups use it: nothing depends on its order.
type AddrHash = std::hash::BuildHasherDefault<AddrHasher>;

#[derive(Default)]
struct AddrHasher(u64);

impl std::hash::Hasher for AddrHasher {
    fn write(&mut self, bytes: &[u8]) {
        for &b in bytes {
            self.0 = (self.0.rotate_left(5) ^ u64::from(b)).wrapping_mul(0x517c_c1b7_2722_0a95);
        }
    }

    fn write_u32(&mut self, addr: u32) {
        self.0 = (self.0.rotate_left(5) ^ u64::from(addr)).wrapping_mul(0x517c_c1b7_2722_0a95);
    }

    fn finish(&self) -> u64 {
        self.0.rotate_left(26)
    }
}

unsafe extern "C" fn trap_trampoline(userdata: *mut std::ffi::c_void, addr: u32) {
    let table = &mut *(userdata as *mut TrapTable);
    // The core's address filter is approximate and may offer an address
    // that was never registered, so an unknown one is simply not ours.
    let Some(handler) = table.handlers.get_mut(&addr) else {
        return;
    };
    // A borrow of the instance for the length of the handler. The core
    // is inside `run_frame` on this same instance, so this is the one
    // place an `&mut Nds` is manufactured rather than passed down; the
    // handler may do anything a caller could except run another frame.
    let mut nds = Nds {
        ptr: table.ptr,
        state_buf_hint: 0,
        // A borrowed wrapper never serializes, and an epoch of 0 could
        // not match a real console's anyway.
        state_epoch: 0,
        _host: None,
        traps: None,
        traps7: None,
        watches: None,
        watches7: None,
        display: DisplayFrames::default(),
    };
    handler(&mut nds);
    // The borrowed wrapper must not free the instance or disarm the
    // traps it was called from.
    std::mem::forget(nds);
}

// The core's only cross-instance state is a thread_local re-pinned on
// every entry, so moving an instance between threads is sound as long as
// calls aren't concurrent — which &mut enforces.
unsafe impl Send for Nds {}

#[derive(Debug, thiserror::Error)]
pub enum Error {
    #[error("cart rejected (not a parseable NDS ROM)")]
    BadRom,
    #[error("DS firmware favorite color must be in 0..=15 (got {0})")]
    InvalidFirmwareColor(u8),
    #[error("savestate failed")]
    Savestate,
}

/// Whether this build runs consoles on the JIT ([`Nds::set_jit`]) or
/// has only the interpreter.
pub fn jit_built() -> bool {
    unsafe { melonds_sys::mds_jit_built() != 0 }
}

impl Nds {
    /// Boot a retail cart with FreeBIOS + generated firmware. The
    /// firmware MAC is uniquified by `instance_id` — part of the
    /// simulation, so a linked pair uses 0 and 1 on every peer. `host`
    /// receives this instance's callbacks and nothing else's; whatever
    /// tells one seat from another lives in it.
    pub fn new(rom: &[u8], save: Option<&[u8]>, instance_id: u32, host: Box<dyn Host>) -> Result<Self, Error> {
        Self::new_with_firmware_color(rom, save, instance_id, host, None)
    }

    /// Like [`Self::new`], with an optional favorite-color index in the
    /// generated firmware. `None` preserves the generated default.
    /// An index outside `0..=15` returns [`Error::InvalidFirmwareColor`].
    pub fn new_with_firmware_color(
        rom: &[u8],
        save: Option<&[u8]>,
        instance_id: u32,
        host: Box<dyn Host>,
        firmware_color: Option<u8>,
    ) -> Result<Self, Error> {
        let firmware_color = match firmware_color {
            None => -1,
            Some(color @ 0..=15) => i32::from(color),
            Some(color) => return Err(Error::InvalidFirmwareColor(color)),
        };
        // The vtable is static and identical for every instance; what
        // varies per instance rides in `userdata`.
        static VTABLE_INSTALLED: std::sync::Once = std::sync::Once::new();
        VTABLE_INSTALLED.call_once(|| unsafe {
            // On wasm32 no loader has run the C++ static constructors;
            // this Once is the "before anything else" the sys crate
            // asks for. See melonds_sys::run_static_ctors.
            #[cfg(target_arch = "wasm32")]
            melonds_sys::run_static_ctors();
            melonds_sys::mds_set_host_vtable(&VTABLE);
        });
        let host = Box::new(host);
        let (save_ptr, save_len) = match save {
            Some(s) => (s.as_ptr(), s.len() as u32),
            None => (std::ptr::null(), 0),
        };
        let ptr = unsafe {
            melonds_sys::mds_nds_new_with_firmware_color(
                rom.as_ptr(),
                rom.len() as u32,
                save_ptr,
                save_len,
                instance_id as i32,
                &*host as *const Box<dyn Host> as *mut std::ffi::c_void,
                firmware_color,
            )
        };
        if ptr.is_null() {
            return Err(Error::BadRom);
        }
        Ok(Nds {
            ptr,
            state_buf_hint: 0,
            state_epoch: STATE_EPOCH.fetch_add(1, std::sync::atomic::Ordering::Relaxed),
            _host: Some(host),
            traps: None,
            traps7: None,
            watches: None,
            watches7: None,
            display: DisplayFrames::default(),
        })
    }

    /// Install execution traps: `handler` runs just before the ARM9
    /// executes any of `addrs`, and is told which address it stopped
    /// at. A handler may read and write memory and may
    /// [`jump`](Self::jump) to redirect execution, which is how a
    /// caller walks the game through its own code instead of pressing
    /// its buttons.
    ///
    /// Traps run under the JIT: a trapped address always starts its own
    /// compiled block, and the dispatcher runs the handler just before
    /// that block — the same "just before the instruction" the
    /// interpreter delivers, at full JIT speed for everything between.
    /// Changing the trap set re-forms the block cache, so installs are
    /// for scripted stretches, not per-frame toggling.
    ///
    /// Traps are host state: they are not written to savestates, so a
    /// [`load_state`](Self::load_state) keeps whatever is installed now.
    pub fn set_traps(&mut self, traps: Vec<(u32, Box<dyn FnMut(&mut Nds)>)>) {
        let addrs: Vec<u32> = traps.iter().map(|(addr, _)| *addr).collect();
        let table = Box::new(TrapTable {
            handlers: traps.into_iter().collect(),
            ptr: self.ptr,
        });
        unsafe {
            melonds_sys::mds_set_traps(
                self.ptr,
                addrs.as_ptr(),
                addrs.len() as u32,
                if addrs.is_empty() { None } else { Some(trap_trampoline) },
                &*table as *const TrapTable as *mut std::ffi::c_void,
            )
        };
        // Dropped only once the core is no longer pointing at it.
        self.traps = (!addrs.is_empty()).then_some(table);
    }

    /// The longest the ARM9 runs ahead of the ARM7 in one slice of the
    /// main loop, in system cycles: 256 unless set. Longer slices cost
    /// less to run and interleave the two CPUs more coarsely, so the
    /// same inputs make a different match — two consoles that must
    /// agree on one must use the same value. Host state: savestates
    /// don't carry it.
    pub fn set_max_slice_cycles(&mut self, cycles: u32) {
        unsafe { melonds_sys::mds_set_max_slice(self.ptr, cycles) }
    }

    /// [`set_traps`](Self::set_traps), but for the ARM7 — where the
    /// platform code the game leans on actually runs: the sound engine,
    /// the wireless stack, the cartridge backup server. A walk that has
    /// to answer one of those waits needs its feet on this side too.
    ///
    /// Same contracts throughout: handlers may read and write memory and
    /// may [`arm7_jump`](Self::arm7_jump); this CPU's trapped addresses
    /// become its own block boundaries, exactly as the ARM9's do.
    pub fn set_traps7(&mut self, traps: Vec<(u32, Box<dyn FnMut(&mut Nds)>)>) {
        let addrs: Vec<u32> = traps.iter().map(|(addr, _)| *addr).collect();
        let table = Box::new(TrapTable {
            handlers: traps.into_iter().collect(),
            ptr: self.ptr,
        });
        unsafe {
            melonds_sys::mds_set_traps7(
                self.ptr,
                addrs.as_ptr(),
                addrs.len() as u32,
                if addrs.is_empty() { None } else { Some(trap_trampoline) },
                &*table as *const TrapTable as *mut std::ffi::c_void,
            )
        };
        self.traps7 = (!addrs.is_empty()).then_some(table);
    }

    /// Install ARM9 data-read watches: `handler` runs when the CPU reads
    /// any of `addrs`, from inside the load and before the value reaches
    /// its register — so [`pc`](Self::pc) names the reading instruction
    /// and [`reg`](Self::reg) reads that instruction's registers.
    ///
    /// This answers the question a trap cannot. A trap finds code by its
    /// address, which is no help when you know a variable matters but
    /// not who reads it: if nothing branches on the value there is no
    /// coverage difference to diff, and if the access is computed there
    /// is no literal to search the binary for. A watch finds the reader
    /// by what it touches.
    ///
    /// **Observation only.** Do not [`jump`](Self::jump) from a watch
    /// handler: the load it interrupted still has to complete, and the
    /// instruction is mid-execution rather than about to start.
    ///
    /// Byte reads report their own address; wider ones report the
    /// aligned address the load goes to — so watch the word a field sits
    /// in, not only the field's own byte. As with the traps, the address
    /// the handler receives is authoritative: the core's filter is
    /// approximate and unregistered addresses are dropped here.
    ///
    /// **A watch takes the console off the JIT** for as long as one is
    /// installed, because compiled code reads memory without asking.
    /// That costs a large multiple of the emulator's speed and shifts
    /// emulated timing, so this is an instrument for scouting a single
    /// run — never something to leave installed in a session. Pass an
    /// empty vec to remove the watches and hand the console back.
    pub fn set_watches(&mut self, watches: Vec<(u32, Box<dyn FnMut(&mut Nds)>)>) {
        let addrs: Vec<u32> = watches.iter().map(|(addr, _)| *addr).collect();
        let table = Box::new(TrapTable {
            handlers: watches.into_iter().collect(),
            ptr: self.ptr,
        });
        unsafe {
            melonds_sys::mds_set_watches(
                self.ptr,
                addrs.as_ptr(),
                addrs.len() as u32,
                if addrs.is_empty() { None } else { Some(trap_trampoline) },
                &*table as *const TrapTable as *mut std::ffi::c_void,
            )
        };
        self.watches = (!addrs.is_empty()).then_some(table);
    }

    /// [`set_watches`](Self::set_watches), but for the ARM7 — same
    /// contracts, including that either processor's watches take the
    /// whole console off the JIT.
    pub fn set_watches7(&mut self, watches: Vec<(u32, Box<dyn FnMut(&mut Nds)>)>) {
        let addrs: Vec<u32> = watches.iter().map(|(addr, _)| *addr).collect();
        let table = Box::new(TrapTable {
            handlers: watches.into_iter().collect(),
            ptr: self.ptr,
        });
        unsafe {
            melonds_sys::mds_set_watches7(
                self.ptr,
                addrs.as_ptr(),
                addrs.len() as u32,
                if addrs.is_empty() { None } else { Some(trap_trampoline) },
                &*table as *const TrapTable as *mut std::ffi::c_void,
            )
        };
        self.watches7 = (!addrs.is_empty()).then_some(table);
    }

    /// One ARM9 general register, 0-15. Inside a trap this is how a
    /// handler reaches the object the trapped function was working on —
    /// reading `r4` to find a menu's state block, say, so the selection
    /// its confirm is about to read can be written first.
    ///
    /// Register 15 is the raw prefetch pointer, two instructions ahead;
    /// [`pc`](Self::pc) is the instruction's own address.
    pub fn reg(&mut self, i: u32) -> u32 {
        unsafe { melonds_sys::mds_arm9_reg(self.ptr, i) }
    }

    pub fn set_reg(&mut self, i: u32, val: u32) {
        unsafe { melonds_sys::mds_arm9_set_reg(self.ptr, i, val) }
    }

    /// Whether the ARM9 is executing Thumb, which is what decides bit 0
    /// of a [`jump`](Self::jump) target.
    pub fn thumb(&mut self) -> bool {
        unsafe { melonds_sys::mds_arm9_thumb(self.ptr) != 0 }
    }

    /// Redirect the ARM9. `addr` is an interworking address — bit 0 set
    /// means Thumb, exactly as `BX` reads it. Called from a trap
    /// handler, this replaces the trapped instruction with a jump.
    pub fn jump(&mut self, addr: u32) {
        unsafe { melonds_sys::mds_arm9_jump(self.ptr, addr) }
    }

    /// Redirect the ARM9 within the instruction set it is already
    /// running — the common case for a handler steering the game
    /// through its own code.
    pub fn jump_here(&mut self, addr: u32) {
        let thumb = self.thumb();
        self.jump(addr | u32::from(thumb));
    }

    /// One ARM7 general register, 0-15; the mirror of [`reg`](Self::reg).
    pub fn arm7_reg(&mut self, i: u32) -> u32 {
        unsafe { melonds_sys::mds_arm7_reg(self.ptr, i) }
    }

    pub fn arm7_set_reg(&mut self, i: u32, val: u32) {
        unsafe { melonds_sys::mds_arm7_set_reg(self.ptr, i, val) }
    }

    /// Whether the ARM7 is executing Thumb.
    pub fn arm7_thumb(&mut self) -> bool {
        unsafe { melonds_sys::mds_arm7_thumb(self.ptr) != 0 }
    }

    /// Redirect the ARM7; `addr` is an interworking address, as
    /// [`jump`](Self::jump) is for the ARM9.
    pub fn arm7_jump(&mut self, addr: u32) {
        unsafe { melonds_sys::mds_arm7_jump(self.ptr, addr) }
    }

    /// Redirect the ARM7 within its current instruction set.
    pub fn arm7_jump_here(&mut self, addr: u32) {
        let thumb = self.arm7_thumb();
        self.arm7_jump(addr | u32::from(thumb));
    }

    /// The address of the instruction the ARM7 is about to execute.
    pub fn arm7_pc(&mut self) -> u32 {
        unsafe { melonds_sys::mds_arm7_pc(self.ptr) }
    }

    /// Reads and writes through the ARM7's bus — the only way to see
    /// ARM7-private WRAM, which is where the platform code keeps its
    /// state.
    pub fn arm7_read32(&mut self, addr: u32) -> u32 {
        unsafe { melonds_sys::mds_arm7_read32(self.ptr, addr) }
    }

    pub fn arm7_read16(&mut self, addr: u32) -> u16 {
        unsafe { melonds_sys::mds_arm7_read16(self.ptr, addr) }
    }

    pub fn arm7_read8(&mut self, addr: u32) -> u8 {
        unsafe { melonds_sys::mds_arm7_read8(self.ptr, addr) }
    }

    pub fn arm7_write32(&mut self, addr: u32, val: u32) {
        unsafe { melonds_sys::mds_arm7_write32(self.ptr, addr, val) }
    }

    pub fn arm7_write16(&mut self, addr: u32, val: u16) {
        unsafe { melonds_sys::mds_arm7_write16(self.ptr, addr, val) }
    }

    pub fn arm7_write8(&mut self, addr: u32, val: u8) {
        unsafe { melonds_sys::mds_arm7_write8(self.ptr, addr, val) }
    }

    /// Pin the cart RTC to a fixed date/time. Call before [`boot`](Self::boot).
    pub fn set_rtc(&mut self, year: i32, month: i32, day: i32, hour: i32, minute: i32, second: i32) {
        unsafe { melonds_sys::mds_rtc_set(self.ptr, year, month, day, hour, minute, second) }
    }

    /// Reset and direct-boot into the cart.
    pub fn boot(&mut self) {
        unsafe { melonds_sys::mds_boot(self.ptr) }
    }

    /// Run one video frame. Returns emulated scanlines (0 = core stopped).
    pub fn run_frame(&mut self) -> u32 {
        // With a display renderer, lend the core a buffer of the frame's
        // size to read its picture into.
        let need = unsafe { melonds_sys::mds_display_needed(self.ptr) };
        if need == 0 {
            return unsafe { melonds_sys::mds_run_frame(self.ptr) };
        }
        let d = &mut self.display;
        if d.next.len() < need {
            d.next = d.spare();
            d.next.resize(need, 0);
        }
        unsafe { melonds_sys::mds_display_set_target(self.ptr, d.next.as_mut_ptr(), d.next.len()) };
        let lines = unsafe { melonds_sys::mds_run_frame(self.ptr) };
        unsafe { melonds_sys::mds_display_set_target(self.ptr, std::ptr::null_mut(), 0) };
        let (mut w, mut h) = (0u32, 0u32);
        let fresh = unsafe { melonds_sys::mds_display_take(self.ptr, &mut w, &mut h) };
        match fresh {
            3 => {
                let slot = unsafe { melonds_sys::mds_display_share_written(self.ptr) };
                d.share_written = usize::try_from(slot).ok();
            }
            1 | 2 => d.read_back = true,
            _ => {}
        }
        if matches!(fresh, 1..=3) {
            d.unsettled = d.unsettled.saturating_sub(1);
        }
        match fresh {
            // Read into the lent buffer.
            1 => {
                let pixels = std::mem::take(&mut d.next);
                // The next buffer is found at the next frame, once the
                // host has let go of the frame before this one.
                d.publish(w, h, pixels);
            }
            // Read into the core's own frame (the lent one was used up,
            // or too small): copied out.
            2 => {
                let (mut fw, mut fh) = (0u32, 0u32);
                let ptr = unsafe { melonds_sys::mds_display_frame(self.ptr, &mut fw, &mut fh) };
                if !ptr.is_null() {
                    let src = unsafe { std::slice::from_raw_parts(ptr, (fw * fh * 4) as usize) };
                    let mut pixels = d.spare();
                    pixels.clear();
                    pixels.extend_from_slice(src);
                    d.publish(fw, fh, pixels);
                }
            }
            _ => {}
        }
        lines
    }

    /// Set the held keys (active-high, see [`keys`]).
    pub fn set_keys(&mut self, keys: u32) {
        unsafe { melonds_sys::mds_set_keys(self.ptr, keys) }
    }

    pub fn touch(&mut self, x: u16, y: u16) {
        unsafe { melonds_sys::mds_touch(self.ptr, x, y) }
    }

    pub fn release_screen(&mut self) {
        unsafe { melonds_sys::mds_release_screen(self.ptr) }
    }

    /// Hold full-scale white noise on the microphone.
    ///
    /// This build has no host mic behind melonDS's platform hooks, so
    /// static is the only mic input a console here can hear — it is what
    /// a cart that wants a breath or a shout gets. Like the keys it is
    /// an input, set per frame: the generator behind it is savestated,
    /// so a console rewound and re-run over the same inputs hears the
    /// same noise it did the first time.
    pub fn set_mic_static(&mut self, on: bool) {
        unsafe { melonds_sys::mds_set_mic_static(self.ptr, on as i32) }
    }

    /// Toggle framebuffer production. Off skips the 2D compositing for
    /// this console — for an instance nobody displays, or ticks whose
    /// output nobody will look at. Emulation (including display capture
    /// into VRAM) is bit-identical either way; only the framebuffer
    /// goes stale while off.
    pub fn set_render(&mut self, enabled: bool) {
        // Back from dark: the last frame is from before it, and so are
        // the readbacks still in the ring then (up to two), and the first
        // frame drawn after it is drawn on a 3D scene from before it.
        if enabled && self.display.dark && self.display.applied.is_some() {
            self.display.unsettled = 4;
        }
        self.display.dark = !enabled;
        unsafe { melonds_sys::mds_set_render(self.ptr, enabled as i32) }
    }

    /// With rendering on, mark the coming frame run as only the one
    /// before a shown frame: up to its frame swap it skips the 2D
    /// compositing of the frame that ends there, which nobody is shown,
    /// but still runs the 3D render the next frame displays (a DS draws
    /// a frame's 3D during the frame before it); after the swap it draws
    /// as usual, since a run is not frame-aligned and the rest of it is
    /// the shown frame. For a rollback's re-run of the tick before the
    /// presented one. Presentation only, like [`set_render`](Self::set_render);
    /// the display renderer's picture is not read back after such a run.
    pub fn set_render_prep(&mut self, prep: bool) {
        unsafe { melonds_sys::mds_set_render_prep(self.ptr, prep as i32) }
    }

    /// Which frame a run that ends in vblank hands over: on (the default)
    /// the one it just finished, off the one before it, a run later. For
    /// a host that holds back a frame it can't vouch for yet: the run
    /// before was drawn in full, or, as a rollback's prep run, draws in
    /// full when this is off before [`set_render_prep`](Self::set_render_prep)
    /// is called. Presentation only; not saved.
    pub fn set_present_finished(&mut self, on: bool) {
        unsafe { melonds_sys::mds_set_present_finished(self.ptr, on as i32) }
    }

    /// Whether this console is running on the JIT right now, for a host's
    /// diagnostics (see [`set_jit`](Self::set_jit)).
    pub fn jit_active(&mut self) -> bool {
        unsafe { melonds_sys::mds_jit_active(self.ptr) != 0 }
    }

    /// Run this console on the JIT (`true`, the default wherever it is
    /// built in, see [`jit_built`]) or on the interpreter. The two time
    /// the CPUs differently, so the same inputs make a different match on
    /// each: choose before the first frame and keep the choice, and make
    /// the same one on every console that has to agree. Does nothing in
    /// a build without the JIT.
    pub fn set_jit(&mut self, enabled: bool) {
        unsafe { melonds_sys::mds_set_jit(self.ptr, enabled as i32) }
    }

    /// Which of the console's framebuffers anyone will look at: bit 0
    /// the top screen, bit 1 the bottom. Both by default.
    ///
    /// A 2D engine whose screen is not shown does not compose it. What it
    /// would have drawn is not state - the capture unit reads engine A
    /// alone - so the console runs the same match either way and only the
    /// framebuffer nobody reads goes stale. For a mode spent on one screen
    /// that is most of the 2D renderer's work.
    pub fn set_displayed_screens(&mut self, screens: u8) {
        unsafe { melonds_sys::mds_set_displayed_screens(self.ptr, screens) }
    }

    /// Draw this console's picture with melonDS's OpenGL renderer at a
    /// higher internal resolution as well, display-only: the software
    /// renderer stays the console's own, and nothing the display renderer
    /// does reaches the emulation, so any setting here leaves the match,
    /// a replay and a savestate exactly as they were.
    ///
    /// Its frames come out of [`display_frame`](Self::display_frame), for
    /// frames run with rendering on. `false` where it can't be had: no
    /// OpenGL renderer in this build, or no OpenGL 3.2 (classic) / 4.3
    /// (compute) driver.
    pub fn set_display_renderer(&mut self, renderer: DisplayRenderer) -> bool {
        // The same settings again: nothing to redo (a redo would hold
        // the picture for the settling frames).
        if self.display.applied == Some(renderer) {
            return true;
        }
        let kind = match renderer.kind {
            DisplayRendererKind::Software => 0,
            DisplayRendererKind::OpenGl => 1,
            DisplayRendererKind::OpenGlCompute => 2,
        };
        let ok = unsafe {
            melonds_sys::mds_set_display_renderer(
                self.ptr,
                kind,
                renderer.scale.clamp(1, 16) as i32,
                renderer.hires_coordinates as i32,
                renderer.better_polygons as i32,
            ) != 0
        };
        // Off, or not to be had: no display frames from here on. A
        // change of settings keeps the last frame up until the new ones
        // have settled (the core holds new readbacks back until then).
        if kind == 0 || !ok {
            let dark = self.display.dark;
            self.display = DisplayFrames { dark, ..DisplayFrames::default() };
        } else {
            self.display.applied = Some(renderer);
            self.display.unsettled = self.display.unsettled.max(1);
        }
        ok
    }

    /// Read the display renderer's frames back at `scale` (1 to its
    /// internal resolution; 0, or above it, is the internal resolution):
    /// the GPU shrinks the picture first, so a window that shows the
    /// screens smaller than they are drawn takes them at the size it
    /// shows. The 3D is still drawn at the internal resolution. From the
    /// next frame drawn; no settling, the frame shown just changes size.
    pub fn set_display_output_scale(&mut self, scale: u8) {
        unsafe { melonds_sys::mds_display_set_output_scale(self.ptr, scale as i32) };
    }

    /// Whether frames run at the pace they are watched (the default):
    /// the display renderer then keeps at most one frame of GPU work
    /// queued, so a window drawing on the same GPU never waits behind
    /// several. Off for frames run as fast as they go (a catch-up, a
    /// seek), which then overlap on the GPU as far as the readback ring
    /// allows.
    pub fn set_display_paced(&mut self, paced: bool) {
        unsafe { melonds_sys::mds_display_set_paced(self.ptr, paced as i32) };
    }

    /// Draw frames into images the host's own graphics API made, on the
    /// GPU, instead of reading them back; `None` reads them back again.
    ///
    /// `handles` are Win32 handles of exportable memory, one dedicated
    /// allocation per image, each an optimal-tiling RGBA8 (`srgb`: sRGB)
    /// image of `width` x `height` (the display frame's size: both screens
    /// side by side) taking `mem_size` bytes. They stay the caller's and
    /// must stay open while in use. A frame goes into the image named with
    /// [`set_display_share_target`](Self::set_display_share_target), if
    /// it fits; otherwise it is read back. `false`: not to be had here.
    pub fn set_display_share(&mut self, images: Option<(&[u64], u64, u32, u32, bool)>) -> bool {
        let ok = match images {
            Some((handles, mem_size, width, height, srgb)) => unsafe {
                melonds_sys::mds_display_share(
                    self.ptr,
                    handles.as_ptr(),
                    handles.len() as i32,
                    mem_size,
                    width,
                    height,
                    srgb as i32,
                ) != 0
            },
            None => unsafe { melonds_sys::mds_display_share(self.ptr, std::ptr::null(), 0, 0, 0, 0, 0) != 0 },
        };
        self.display.share = ok && images.is_some();
        self.display.share_written = None;
        ok
    }

    /// Where shared images stand: `None` when none are given (or the
    /// display renderer that had them went), `Some(false)` when the
    /// driver turned them down (frames are read back), `Some(true)` in use
    /// or about to be.
    pub fn display_share_state(&mut self) -> Option<bool> {
        if !self.display.share {
            return None;
        }
        Some(unsafe { melonds_sys::mds_display_share_state(self.ptr) } >= 0)
    }

    /// The image the next frame drawn goes into (`None`: read it back).
    /// Used up by that frame.
    pub fn set_display_share_target(&mut self, image: Option<usize>) {
        unsafe { melonds_sys::mds_display_share_target(self.ptr, image.map_or(-1, |i| i as i32)) };
    }

    /// The image the newest frame went into since last asked, whole on
    /// the GPU; and whether any frame was read back instead since then.
    pub fn take_display_share_written(&mut self) -> (Option<usize>, bool) {
        let r = (self.display.share_written.take(), self.display.read_back);
        self.display.read_back = false;
        r
    }

    /// Whether a frame drawn with the display renderer's present settings
    /// has come out since they were set: until then the last frame is an
    /// older one, held up while the new settings settle.
    pub fn display_settled(&self) -> bool {
        self.display.unsettled == 0
    }

    /// The display renderer's last frame: RGBA8, both screens side by
    /// side (top on the left), `(width, height, pixels)` with width
    /// `512 * scale`. `None` without a display renderer, or before its
    /// first frame.
    pub fn display_frame(&mut self) -> Option<(u32, u32, &[u8])> {
        self.display.current.as_ref().map(|(w, h, px)| (*w, *h, &px[..]))
    }

    /// [`display_frame`](Self::display_frame), shared: the same buffer,
    /// never written again while anyone holds it.
    pub fn display_frame_shared(&self) -> Option<(u32, u32, std::sync::Arc<Vec<u8>>)> {
        self.display.current.clone()
    }

    /// The current front framebuffers (top, bottom), 256x192 each, in
    /// the DS compositor's native color precision. `None` until a frame
    /// has rendered.
    pub fn framebuffers(&mut self) -> Option<(&[UnpackedBgr666], &[UnpackedBgr666])> {
        let mut top = std::ptr::null();
        let mut bottom = std::ptr::null();
        let ok = unsafe { melonds_sys::mds_framebuffers(self.ptr, &mut top, &mut bottom) };
        if ok == 0 {
            return None;
        }
        let n = SCREEN_WIDTH * SCREEN_HEIGHT;
        unsafe {
            Some((
                std::slice::from_raw_parts(top.cast::<UnpackedBgr666>(), n),
                std::slice::from_raw_parts(bottom.cast::<UnpackedBgr666>(), n),
            ))
        }
    }

    /// Drain buffered audio into `out` (interleaved stereo i16).
    /// Returns sample *pairs* written.
    pub fn read_audio(&mut self, out: &mut [i16]) -> usize {
        let max_frames = (out.len() / 2) as i32;
        unsafe { melonds_sys::mds_audio_read(self.ptr, out.as_mut_ptr(), max_frames) as usize }
    }

    /// Sample frames the SPU is holding for the frontend — what
    /// [`read_audio`](Self::read_audio) would hand over right now.
    ///
    /// A frontend that can ask this can leave its audio backlog in the
    /// SPU and take only what it is about to play, rather than pulling
    /// the buffer dry and holding it itself.
    pub fn audio_queued(&mut self) -> usize {
        unsafe { melonds_sys::mds_audio_queued(self.ptr).max(0) as usize }
    }

    /// Remember what a savestate leaves out but frames run ahead would
    /// change: the sound output's own state (the band-limited
    /// synthesizers' held tails and the output ring's positions) and the
    /// firmware's contents, which a game can write. For run-ahead:
    /// checkpoint once the real frame's sound has been read, run ahead,
    /// [`load_state`](Self::load_state) back, then
    /// [`ahead_rewind`](Self::ahead_rewind): the frames run ahead then
    /// leave no trace.
    pub fn ahead_checkpoint(&mut self) {
        unsafe { melonds_sys::mds_ahead_checkpoint(self.ptr) }
    }

    /// Put back what [`ahead_checkpoint`](Self::ahead_checkpoint) kept,
    /// dropping the sound produced since and undoing firmware writes.
    /// Once per checkpoint; does nothing without one.
    pub fn ahead_rewind(&mut self) {
        unsafe { melonds_sys::mds_ahead_rewind(self.ptr) }
    }

    /// The sound output's own state, which a savestate leaves out: the
    /// band-limited synthesizers the console's samples go through on
    /// their way to [`read_audio`](Self::read_audio). Keep it with a
    /// rollback snapshot and [`load_audio_output`](Self::load_audio_output)
    /// it after the state's load, or the re-run's sound carries on from
    /// the guessed frames' synthesizers: a decaying offset, a pop.
    pub fn save_audio_output(&mut self, buf: &mut Vec<u8>) {
        unsafe {
            let n = melonds_sys::mds_audio_output_state_size(self.ptr) as usize;
            buf.resize(n, 0);
            melonds_sys::mds_audio_output_save(self.ptr, buf.as_mut_ptr());
        }
    }

    /// Put back what [`save_audio_output`](Self::save_audio_output)
    /// kept. Ignored if it is not the size this console's would be.
    pub fn load_audio_output(&mut self, buf: &[u8]) {
        unsafe {
            if buf.len() == melonds_sys::mds_audio_output_state_size(self.ptr) as usize {
                melonds_sys::mds_audio_output_load(self.ptr, buf.as_ptr());
            }
        }
    }

    /// Take what this console's sound chip would play from here if its
    /// CPUs stopped: see [`Sustain`]. Into a held one, so a capture per
    /// frame reuses its buffers.
    pub fn capture_sustain(&mut self, into: &mut Sustain) {
        unsafe { melonds_sys::mds_sustain_capture(self.ptr, into.ptr) }
    }

    /// Leave sound channels out of the audio [`read_audio`](Self::read_audio)
    /// gives (bit n = channel n), and out of nothing else: the channels
    /// run, sound capture records and savestates hold just what they
    /// would with none muted, so the console's work is the same. Host
    /// state, like traps: not saved, kept across a
    /// [`load_state`](Self::load_state).
    pub fn set_audio_host_mute(&mut self, mask: u16) {
        unsafe { melonds_sys::mds_audio_set_host_mute(self.ptr, mask) }
    }

    /// Off: make no audio for [`read_audio`](Self::read_audio) at all,
    /// for a console nobody can ever listen to (a live match's remote
    /// seat), which saves its sound synthesis. Only the host's sound:
    /// the console's work, sound capture and savestates are the same
    /// either way. Turning it either way starts from silence, so key it
    /// to what the session is, never to who is listening right now.
    /// Host state, like the mute: not saved, kept across a
    /// [`load_state`](Self::load_state).
    pub fn set_host_audio(&mut self, on: bool) {
        unsafe { melonds_sys::mds_audio_set_host_audio(self.ptr, on as i32) }
    }

    /// Tag the geometry commands the console takes in from now on with
    /// `tag` (0: none), from a trap to a trap say: each polygon a tagged
    /// BEGIN_VTXS starts carries it, for
    /// [`set_hidden_gx_host_tags`](Self::set_hidden_gx_host_tags). The
    /// tag is the host's, kept beside the command: the console never sees
    /// it. Host state, not saved.
    pub fn set_gx_host_tag(&mut self, tag: u8) {
        unsafe { melonds_sys::mds_set_gx_host_tag(self.ptr, tag) }
    }

    /// Leave polygons whose [tag](Self::set_gx_host_tag) shares a bit
    /// with `hidden` out of what is drawn from the next geometry flush on,
    /// and out of nothing else: the geometry engine takes, times, stores
    /// and counts them as it would, so the console's work is the same.
    /// Host state, like traps: not saved, kept across a
    /// [`load_state`](Self::load_state).
    pub fn set_hidden_gx_host_tags(&mut self, hidden: u8) {
        unsafe { melonds_sys::mds_set_hidden_gx_host_tags(self.ptr, hidden) }
    }

    /// Give every polygon and queued geometry command the console holds
    /// now the [tag](Self::set_gx_host_tag) `tag`, and the commands sent
    /// from now until [`set_gx_host_tag`](Self::set_gx_host_tag) sets
    /// another (a draw the load cut in two); leave the polygons of the
    /// picture already set up for drawing out of it if `tag` is
    /// [hidden](Self::set_hidden_gx_host_tags). For geometry a
    /// [`load_state`](Self::load_state) brought in, which comes untagged:
    /// the host decides what it was. The console's work is unchanged.
    pub fn tag_held_gx(&mut self, tag: u8) {
        unsafe { melonds_sys::mds_tag_held_gx(self.ptr, tag) }
    }

    /// The 4 MB main-RAM aperture.
    pub fn main_ram(&mut self) -> &mut [u8] {
        let mut mask = 0u32;
        let ptr = unsafe { melonds_sys::mds_main_ram(self.ptr, &mut mask) };
        unsafe { std::slice::from_raw_parts_mut(ptr, mask as usize + 1) }
    }

    pub fn read32(&mut self, addr: u32) -> u32 {
        unsafe { melonds_sys::mds_arm9_read32(self.ptr, addr) }
    }

    pub fn read16(&mut self, addr: u32) -> u16 {
        unsafe { melonds_sys::mds_arm9_read16(self.ptr, addr) }
    }

    pub fn read8(&mut self, addr: u32) -> u8 {
        unsafe { melonds_sys::mds_arm9_read8(self.ptr, addr) }
    }

    pub fn write32(&mut self, addr: u32, val: u32) {
        unsafe { melonds_sys::mds_arm9_write32(self.ptr, addr, val) }
    }

    pub fn write16(&mut self, addr: u32, val: u16) {
        unsafe { melonds_sys::mds_arm9_write16(self.ptr, addr, val) }
    }

    pub fn write8(&mut self, addr: u32, val: u8) {
        unsafe { melonds_sys::mds_arm9_write8(self.ptr, addr, val) }
    }

    /// ARM9 program counter.
    pub fn pc(&mut self) -> u32 {
        unsafe { melonds_sys::mds_arm9_pc(self.ptr) }
    }

    /// Emulated system-clock cycles since boot (33.513982 MHz domain).
    pub fn sys_timestamp(&mut self) -> u64 {
        unsafe { melonds_sys::mds_sys_timestamp(self.ptr) }
    }

    /// How many savestates had to be written again since the process
    /// started, on every console: a buffer that turned out too small, or
    /// a state whose length moved under the dirty-page shortcut. Each is
    /// a whole extra save; a diagnostics log reads this.
    pub fn savestate_redos() -> u64 {
        SAVESTATE_REDOS.load(std::sync::atomic::Ordering::Relaxed)
    }

    /// Serialize the full instance state into `buf` (cleared first).
    /// Serialize the full instance state into `buf`.
    ///
    /// Rollback calls this every tick, so the buffer is grown rather
    /// than cleared and refilled: handing back the `Vec` from a previous
    /// save reuses its allocation and skips re-zeroing bytes the core is
    /// about to overwrite anyway.
    pub fn save_state(&mut self, buf: &mut Vec<u8>) -> Result<(), Error> {
        self.save_state_since(buf, StateGen::default()).map(|_| ())
    }

    /// Serialize into a buffer that already holds `prev`, moving only
    /// the pages written since. See [`StateGen`]; passing the default
    /// is the same as [`save_state`](Nds::save_state).
    pub fn save_state_since(&mut self, buf: &mut Vec<u8>, prev: StateGen) -> Result<StateGen, Error> {
        let mut first = true;
        // The shortcut needs the buffer to be laid out exactly as that
        // generation left it: same console, same length.
        let mut since = if prev.epoch == self.state_epoch && prev.len == buf.len() {
            prev.gen
        } else {
            0
        };
        loop {
            if !std::mem::take(&mut first) {
                SAVESTATE_REDOS.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
            }
            // The first save probes with a generous ceiling; after that
            // the measured size (plus slack) is the size, and a DS state
            // runs ~6 MB rather than the 20 MB the probe reserves.
            let mut cap = if self.state_buf_hint > 0 {
                self.state_buf_hint
            } else {
                20 << 20
            };
            loop {
                if buf.len() < cap {
                    // Growing keeps what is already there, which is what
                    // the pages this save skips rely on.
                    buf.resize(cap, 0);
                }
                let mut gen = 0u32;
                let n = unsafe {
                    melonds_sys::mds_state_save(self.ptr, buf.as_mut_ptr(), buf.len() as u32, since, &mut gen)
                };
                if n > 0 {
                    let len = n as usize;
                    // A state whose length moved is a state whose pages
                    // moved: the skipped ones are at the wrong offsets
                    // now, so write the whole thing and try again from
                    // scratch. Only a console that changed shape mid
                    // session can reach this.
                    if since != 0 && len != prev.len {
                        since = 0;
                        break;
                    }
                    buf.truncate(len);
                    self.state_buf_hint = len + (64 << 10);
                    return Ok(StateGen { epoch: self.state_epoch, gen, len });
                }
                if cap >= 256 << 20 {
                    return Err(Error::Savestate);
                }
                SAVESTATE_REDOS.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
                cap *= 2;
            }
        }
    }

    /// How many states this console has loaded so far, from 0 at its
    /// creation. Host code that keeps state of its own beside the
    /// console's, in trap handlers say, sees a jump by it (a borrowed
    /// handler's `Nds` reads the console's count, not a copy).
    pub fn loads(&mut self) -> u64 {
        unsafe { melonds_sys::mds_state_loads(self.ptr) }
    }

    /// Where this console's frames spent their time since the last call,
    /// which starts the counts over.
    pub fn take_frame_stats(&mut self) -> FrameStats {
        let mut out = [0u64; 6];
        unsafe { melonds_sys::mds_take_frame_stats(self.ptr, out.as_mut_ptr()) };
        FrameStats {
            frames: out[0],
            run_ns: out[1],
            drawn: out[2],
            drawn_run_ns: out[3],
            present_ns: out[4],
            gpu_wait_ns: out[5],
        }
    }

    pub fn load_state(&mut self, buf: &[u8]) -> Result<(), Error> {
        self.load_state_from(buf, StateGen::default())
    }

    /// Restore from a buffer this console filled at `from`, moving only
    /// the pages written since. See [`StateGen`].
    pub fn load_state_from(&mut self, buf: &[u8], from: StateGen) -> Result<(), Error> {
        let since = if from.epoch == self.state_epoch && from.len == buf.len() {
            from.gen
        } else {
            0
        };
        let ok = unsafe { melonds_sys::mds_state_load(self.ptr, buf.as_ptr(), buf.len() as u32, since) };
        if ok == 1 {
            Ok(())
        } else {
            Err(Error::Savestate)
        }
    }

    /// Snapshot of the cart's save memory.
    pub fn save_memory(&mut self) -> Vec<u8> {
        let len = unsafe { melonds_sys::mds_save_read(self.ptr, std::ptr::null_mut(), 0) };
        if len == 0 {
            return Vec::new();
        }
        let mut out = vec![0u8; len as usize];
        unsafe { melonds_sys::mds_save_read(self.ptr, out.as_mut_ptr(), len) };
        out
    }
}

impl Drop for Nds {
    fn drop(&mut self) {
        // The host box (a field) drops after this body, so the core is
        // gone before the pointer it held goes stale.
        unsafe { melonds_sys::mds_nds_free(self.ptr) }
    }
}

/// A console's sound chip playing on by itself, as a real DS's does when
/// its CPUs stop: every running channel goes on through its sample (round
/// its loop, or to the end of a one-shot) at the volume, pan and pitch it
/// has. [`Nds::capture_sustain`] takes it right after a frame; then
/// [`render`](Self::render) makes, on any thread, what that console would
/// sound like from there with its game frozen: the notes sounding go on,
/// each as its own instrument, at [`rate`](Self::rate) (the console's
/// [`read_audio`](Nds::read_audio) rate). It holds its own copy of all it
/// needs, the sample data included.
pub struct Sustain {
    ptr: *mut melonds_sys::MdsSustain,
}

unsafe impl Send for Sustain {}

impl Sustain {
    pub fn new() -> Self {
        Self { ptr: unsafe { melonds_sys::mds_sustain_new() } }
    }

    /// The next `out.len() / 2` stereo frames, interleaved.
    pub fn render(&mut self, out: &mut [i16]) {
        unsafe { melonds_sys::mds_sustain_render(self.ptr, out.as_mut_ptr(), (out.len() / 2) as i32) }
    }

    /// Frames per second [`render`](Self::render) makes.
    pub fn rate(&self) -> f64 {
        unsafe { melonds_sys::mds_sustain_rate(self.ptr) }
    }

    /// Sample data held, in bytes.
    pub fn held_bytes(&self) -> u32 {
        unsafe { melonds_sys::mds_sustain_held_bytes(self.ptr) }
    }
}

impl Default for Sustain {
    fn default() -> Self {
        Self::new()
    }
}

impl Drop for Sustain {
    fn drop(&mut self) {
        unsafe { melonds_sys::mds_sustain_free(self.ptr) }
    }
}

/// A console's sound at another speed than its game's, as if its music
/// player ran slower or faster: notes last longer or shorter, each at its
/// own pitch and in its own waveform. A second sound chip, copied from
/// the console's by [`start`](Self::start), is given what the console
/// wrote to its own at the stretched times, so nothing is cut or
/// repeated. Host only: the console's work and savestates are the same
/// with it or without.
///
/// Its samples are read out of the console it was started on, so every
/// call takes that console, between its frames.
pub struct Stretch {
    ptr: *mut melonds_sys::MdsStretch,
}

unsafe impl Send for Stretch {}

impl Stretch {
    pub fn new() -> Self {
        Self { ptr: unsafe { melonds_sys::mds_stretch_new() } }
    }

    /// Go on from where `console`'s sound is now. False if its sound
    /// can't be stretched (sound capture is running).
    pub fn start(&mut self, console: &mut Nds) -> bool {
        unsafe { melonds_sys::mds_stretch_start(console.ptr, self.ptr) != 0 }
    }

    /// The sound of what `console` ran since [`start`](Self::start) or
    /// the last call, `factor` times as long, onto the end of `out`
    /// (interleaved stereo). False, with nothing added, if it can't be
    /// made: start again.
    pub fn advance(&mut self, console: &mut Nds, factor: f64, out: &mut Vec<i16>) -> bool {
        unsafe {
            let frames = melonds_sys::mds_stretch_advance(console.ptr, self.ptr, factor);
            if frames < 0 {
                return false;
            }
            let at = out.len();
            out.resize(at + frames as usize * 2, 0);
            melonds_sys::mds_stretch_read(self.ptr, out[at..].as_mut_ptr());
            true
        }
    }

    /// Every note stands exactly where `console`'s own does: its sound
    /// can take over again without a jump.
    pub fn in_step(&self, console: &mut Nds) -> bool {
        unsafe { melonds_sys::mds_stretch_in_step(console.ptr, self.ptr) != 0 }
    }

    /// How many frames of its own sound, up to the end of the last tick,
    /// `console` has yet to hand over ([`Nds::read_audio`] gives it in
    /// blocks).
    pub fn console_behind(&self, console: &mut Nds) -> f64 {
        unsafe { melonds_sys::mds_stretch_console_behind(console.ptr, self.ptr) }
    }

    /// Become a copy of `from`, for a rollback to come back to.
    pub fn copy_from(&mut self, from: &Stretch) {
        unsafe { melonds_sys::mds_stretch_copy(self.ptr, from.ptr) }
    }

    /// [`Nds::capture_sustain`], from the end of the last tick made here.
    pub fn capture_sustain(&self, console: &mut Nds, into: &mut Sustain) {
        unsafe { melonds_sys::mds_stretch_capture_sustain(console.ptr, self.ptr, into.ptr) }
    }
}

impl Default for Stretch {
    fn default() -> Self {
        Self::new()
    }
}

impl Drop for Stretch {
    fn drop(&mut self) {
        unsafe { melonds_sys::mds_stretch_free(self.ptr) }
    }
}
