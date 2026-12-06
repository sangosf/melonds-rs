//! What a savestate load costs: into the console that wrote it, with and
//! without the dirty-page shortcut, and into a second console.
//!
//!     cargo run --release --example loadcost -- <rom.nds> [frames]

struct Offline;
impl melonds::Host for Offline {}

fn ms(t: std::time::Instant) -> f64 {
    t.elapsed().as_secs_f64() * 1000.0
}

fn main() {
    let mut args = std::env::args().skip(1);
    let rom = std::fs::read(args.next().expect("rom")).unwrap();
    let frames: u32 = args.next().map(|s| s.parse().unwrap()).unwrap_or(900);
    let boot = || {
        let mut nds = melonds::Nds::new(&rom, None, 0, Box::new(Offline)).unwrap();
        nds.set_rtc(2026, 1, 1, 0, 0, 0);
        nds.boot();
        nds
    };
    let mut a = boot();
    let mut b = boot();
    for _ in 0..frames {
        a.run_frame();
    }
    let bf: u32 = std::env::var("BFRAMES").ok().and_then(|v| v.parse().ok()).unwrap_or(5);
    for _ in 0..bf {
        b.run_frame();
    }
    if std::env::args().nth(3).is_some() {
        // A console that has saved once knows which pages to ask about.
        let mut scratch = Vec::new();
        b.save_state(&mut scratch).unwrap();
    }
    let mut buf = Vec::new();
    let mut gen = a.save_state_since(&mut buf, Default::default()).unwrap();
    for round in 0..5 {
        a.run_frame();
        let t = std::time::Instant::now();
        gen = a.save_state_since(&mut buf, gen).unwrap();
        let save = ms(t);
        a.run_frame();
        let t = std::time::Instant::now();
        a.load_state_from(&buf, gen).unwrap();
        let delta = ms(t);
        a.run_frame();
        let t = std::time::Instant::now();
        a.load_state(&buf).unwrap();
        let full_same = ms(t);
        let t = std::time::Instant::now();
        a.load_state(&buf).unwrap();
        let full_same2 = ms(t);
        let t = std::time::Instant::now();
        b.load_state(&buf).unwrap();
        let full_other = ms(t);
        let t = std::time::Instant::now();
        b.load_state(&buf).unwrap();
        let full_other_again = ms(t);
        let t = std::time::Instant::now();
        let mut copy = vec![0u8; buf.len()];
        copy.copy_from_slice(&buf);
        let memcpy = ms(t);
        b.run_frame();
        println!("round {round}: {} bytes; delta save {save:.2} ms; delta load {delta:.2}; full load same console {full_same:.2} then {full_same2:.2}; other console {full_other:.2}, again {full_other_again:.2}; plain copy {memcpy:.2}", buf.len());
    }
}
