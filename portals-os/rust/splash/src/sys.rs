//! The few libc calls the splash needs (no crates).
use std::os::raw::{c_int, c_ulong, c_void};
use std::sync::atomic::{AtomicBool, Ordering};

extern "C" {
    pub fn ioctl(fd: c_int, request: c_ulong, ...) -> c_int;
    pub fn mmap(addr: *mut c_void, len: usize, prot: c_int, flags: c_int, fd: c_int, off: i64)
        -> *mut c_void;
    pub fn munmap(addr: *mut c_void, len: usize) -> c_int;
    fn signal(sig: c_int, handler: usize) -> usize;
    fn kill(pid: c_int, sig: c_int) -> c_int;
}

pub const PROT_READ: c_int = 1;
pub const PROT_WRITE: c_int = 2;
pub const MAP_SHARED: c_int = 1;
pub const MAP_FAILED: *mut c_void = !0usize as *mut c_void;
pub const O_NOCTTY: i32 = 0o400;

// <linux/fb.h>
pub const FBIOGET_VSCREENINFO: c_ulong = 0x4600;
pub const FBIOGET_FSCREENINFO: c_ulong = 0x4602;
// <linux/kd.h>
pub const KDSETMODE: c_ulong = 0x4B3A;
pub const KDGETMODE: c_ulong = 0x4B3B;
pub const KD_TEXT: c_int = 0;
pub const KD_GRAPHICS: c_int = 1;

const SIGINT: c_int = 2;
const SIGTERM: c_int = 15;
const SIGPIPE: c_int = 13;
const SIG_IGN: usize = 1;

pub static STOP: AtomicBool = AtomicBool::new(false);

extern "C" fn on_signal(_sig: c_int) {
    STOP.store(true, Ordering::SeqCst);
}

/// SIGTERM and SIGINT only set STOP; the main loop then cleans up.
pub fn catch_signals() {
    unsafe {
        signal(SIGTERM, on_signal as extern "C" fn(c_int) as usize);
        signal(SIGINT, on_signal as extern "C" fn(c_int) as usize);
        signal(SIGPIPE, SIG_IGN);
    }
}

pub fn stopped() -> bool {
    STOP.load(Ordering::SeqCst)
}

/// Is the process alive (signal 0) and not a zombie waiting for its parent?
pub fn alive(pid: i32) -> bool {
    if pid <= 0 || unsafe { kill(pid, 0) } != 0 {
        return false;
    }
    match std::fs::read_to_string(format!("/proc/{pid}/stat")) {
        // "pid (comm) S ...": the state follows the last ')'
        Ok(st) => !matches!(st.rsplit(')').next().map(str::trim_start), Some(s) if s.starts_with('Z')),
        Err(_) => true,
    }
}

pub fn terminate(pid: i32) {
    if pid > 0 {
        unsafe {
            kill(pid, SIGTERM);
        }
    }
}
