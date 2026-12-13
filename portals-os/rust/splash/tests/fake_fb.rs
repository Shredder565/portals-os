//! The real program against a plain file standing in for /dev/fb0.
use std::fs;
use std::path::{Path, PathBuf};
use std::process::{Child, Command, ExitStatus, Stdio};
use std::thread::sleep;
use std::time::{Duration, Instant};

const BIN: &str = env!("CARGO_BIN_EXE_portals-splash");
const BG: u32 = 0x1A0F08;

struct Env {
    dir: PathBuf,
    fb: PathBuf,
    run: PathBuf,
}

impl Env {
    fn new(name: &str) -> Env {
        let dir = std::env::temp_dir().join(format!("portals-splash-it-{}-{name}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        Env { fb: dir.join("fb"), run: dir.join("run"), dir }
    }

    fn cmd(&self, info: &str, args: &[&str]) -> Command {
        let mut c = Command::new(BIN);
        c.args(args)
            .env("PORTALS_SPLASH_FB", &self.fb)
            .env("PORTALS_SPLASH_FBINFO", info)
            .env("PORTALS_SPLASH_RUN", &self.run)
            .env("PORTALS_SPLASH_TTY", "none")
            .stdout(Stdio::null());
        c
    }

    fn start(&self, info: &str, args: &[&str]) -> Child {
        self.cmd(info, args).spawn().unwrap()
    }

    fn tell(&self, args: &[&str]) {
        let st = self.cmd("1024x768x32", args).status().unwrap();
        assert!(st.success());
    }

    /// Pixel x,y of a 32-bit stand-in framebuffer of the given width.
    fn pixel(&self, width: usize, x: usize, y: usize) -> u32 {
        let d = fs::read(&self.fb).unwrap();
        let i = (y * width + x) * 4;
        u32::from_le_bytes([d[i], d[i + 1], d[i + 2], d[i + 3]])
    }

    fn snapshot(&self) -> Vec<u8> {
        fs::read(&self.fb).unwrap_or_default()
    }
}

impl Drop for Env {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.dir);
    }
}

fn wait_until(limit: Duration, mut f: impl FnMut() -> bool) -> bool {
    let end = Instant::now() + limit;
    while Instant::now() < end {
        if f() {
            return true;
        }
        sleep(Duration::from_millis(20));
    }
    false
}

fn wait_exit(c: &mut Child, limit: Duration) -> Option<ExitStatus> {
    let end = Instant::now() + limit;
    loop {
        if let Some(st) = c.try_wait().unwrap() {
            return Some(st);
        }
        if Instant::now() > end {
            let _ = c.kill();
            let _ = c.wait();
            return None;
        }
        sleep(Duration::from_millis(10));
    }
}

fn is_running(run: &Path) -> bool {
    run.join("pid").exists()
}

#[test]
fn draws_animates_takes_messages_and_quits() {
    let e = Env::new("quit");
    let mut c = e.start("1024x768x32", &[]);
    assert!(wait_until(Duration::from_secs(5), || is_running(&e.run) && e.pixel(1024, 0, 0) == BG));
    // the logo is in the middle, a bit above the centre
    assert!(wait_until(Duration::from_secs(2), || e.pixel(1024, 512, 768 * 42 / 100) != BG));
    // the dots move
    let a = e.snapshot();
    assert!(wait_until(Duration::from_secs(2), || e.snapshot() != a), "no animation");
    // a message appears under the dots
    let text_rows = |e: &Env| {
        let d = e.snapshot();
        (600..700).any(|y| (0..1024).any(|x| {
            let i = (y * 1024 + x) * 4;
            (u32::from_le_bytes([d[i], d[i + 1], d[i + 2], d[i + 3]]) >> 16) & 0xFF > 0x90
        }))
    };
    assert!(!text_rows(&e));
    e.tell(&["--message", "Hello there"]);
    assert!(wait_until(Duration::from_secs(2), || text_rows(&e)), "message not drawn");
    // progress: the update screen has no logo
    e.tell(&["--progress", "30"]);
    assert!(wait_until(Duration::from_secs(2), || e.pixel(1024, 512, 768 * 42 / 100) == BG));
    // --quit waits until it is gone
    let t = Instant::now();
    e.tell(&["--quit"]);
    assert!(t.elapsed() < Duration::from_secs(3));
    let st = wait_exit(&mut c, Duration::from_secs(2)).expect("still running after --quit");
    assert!(st.success());
    assert!(!is_running(&e.run));
    assert!(e.run.join("boot-done").exists());
    // the start-up splash does not come back in the same boot
    let mut again = e.start("1024x768x32", &[]);
    let st = wait_exit(&mut again, Duration::from_secs(2)).expect("started twice");
    assert!(st.success());
}

#[test]
fn stops_on_sigterm_and_draws_16_bit() {
    let e = Env::new("term");
    let mut c = e.start("800x600x16", &["--mode", "reboot"]);
    assert!(wait_until(Duration::from_secs(5), || is_running(&e.run)));
    // background in RGB565
    let bg565 = ((0x1Au16 >> 3) << 11) | ((0x0Fu16 >> 2) << 5) | (0x08 >> 3);
    assert!(wait_until(Duration::from_secs(2), || {
        let d = e.snapshot();
        d.len() == 800 * 600 * 2 && u16::from_le_bytes([d[0], d[1]]) == bg565
    }));
    // libc kill(2): the Debian build container has no `kill` program (procps)
    extern "C" {
        fn kill(pid: i32, sig: i32) -> i32;
    }
    assert_eq!(unsafe { kill(c.id() as i32, 15) }, 0, "SIGTERM not sent");
    let st = wait_exit(&mut c, Duration::from_secs(2)).expect("still running after SIGTERM");
    assert!(st.success());
    assert!(!is_running(&e.run));
}

#[test]
fn gives_up_by_itself() {
    let e = Env::new("timeout");
    let mut c = e.start("320x240x24", &["--timeout", "0.5"]);
    let st = wait_exit(&mut c, Duration::from_secs(4)).expect("time-out did not stop it");
    assert!(st.success());
    assert_eq!(fs::metadata(&e.fb).unwrap().len(), 320 * 240 * 3);
}

#[test]
fn no_framebuffer_is_fine() {
    let e = Env::new("nofb");
    let mut c = Command::new(BIN)
        .env("PORTALS_SPLASH_FB", e.dir.join("missing"))
        .env("PORTALS_SPLASH_FB_WAIT_MS", "200")
        .env("PORTALS_SPLASH_RUN", &e.run)
        .env("PORTALS_SPLASH_TTY", "none")
        .spawn()
        .unwrap();
    let st = wait_exit(&mut c, Duration::from_secs(3)).expect("hangs without a framebuffer");
    assert!(st.success());
}

#[test]
fn telling_nobody_is_fine() {
    let e = Env::new("client");
    e.tell(&["--quit"]);
    e.tell(&["--message", "x", "--progress", "5"]);
    assert_eq!(fs::read_to_string(e.run.join("progress")).unwrap(), "5");
    let st = Command::new(BIN).args(["--progress", "lots"]).status().unwrap();
    assert_eq!(st.code(), Some(2));
}

#[test]
fn renders_png() {
    let e = Env::new("png");
    let out = e.dir.join("a.png");
    let st = Command::new(BIN)
        .args(["--render-to", out.to_str().unwrap(), "640x480", "--message", "Hi"])
        .status()
        .unwrap();
    assert!(st.success());
    let d = fs::read(&out).unwrap();
    assert_eq!(&d[..8], b"\x89PNG\r\n\x1a\n");
    assert_eq!(&d[16..24], &[0, 0, 2, 128, 0, 0, 1, 224]);
}
