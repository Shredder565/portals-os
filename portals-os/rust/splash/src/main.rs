//! portals-splash: the Portals start-up, shut-down and update screen.
//!
//! Draws the Portals logo and a ring of spinning dots (like Windows) on the
//! Linux framebuffer, about 60 times a second, with nothing but libc.
//!
//!     portals-splash [--mode boot|reboot|poweroff] [--timeout SECONDS]
//!                    [--message TEXT] [--progress N] [--retain]
//!         Run the splash until told to stop (systemd starts it).
//!     portals-splash --message TEXT | --progress N | --quit [--retain]
//!         Tell the running splash (and return at once).
//!     portals-splash --render-to FILE.png WIDTHxHEIGHT [--mode M]
//!                    [--message TEXT] [--progress N] [--frame N]
//!         Draw one frame into a PNG (tests, screenshots; --frame: 1/60 s).
//!
//! It never stands in the way of booting: without a framebuffer it exits
//! quietly, it stops on SIGTERM/SIGINT, `--quit` or after the time-out
//! (120 s; while an update reports progress: 30 minutes after the last
//! report), and any error ends it with status 0.
mod control;
mod draw;
mod fb;
mod font;
mod png;
mod scene;
mod sys;

use draw::{Canvas, Rect};
use fb::Framebuffer;
use font::Font;
use scene::{Mode, State};
use std::fs::{File, OpenOptions};
use std::os::raw::c_int;
use std::os::unix::fs::OpenOptionsExt;
use std::os::unix::io::AsRawFd;
use std::path::Path;
use std::time::{Duration, Instant};

const DEFAULT_TIMEOUT: f64 = 120.0;
const UPDATE_TIMEOUT: f64 = 1800.0;
const FRAME: Duration = Duration::from_micros(16_667);
const FB_WAIT: Duration = Duration::from_secs(5);

const USAGE: &str = "\
usage: portals-splash [--mode boot|reboot|poweroff] [--timeout SECONDS] [--retain]
       portals-splash --message TEXT | --progress N | --quit [--retain]
       portals-splash --render-to FILE.png WIDTHxHEIGHT [--mode M] [--message TEXT]
                      [--progress N] [--frame N]

  --mode M        boot (logo and dots), reboot (\"Restarting\"), poweroff (\"Shutting down\")
  --message TEXT  text under the dots; \\n starts a second line; \"\" removes it
  --progress N    an update is being installed: \"Working on updates N%\" (none: stop)
  --quit          stop the running splash
  --retain        on stopping, leave the picture and the console in graphics mode
  --timeout S     stop by itself after S seconds (default 120; 0: never)
  --daemon        run the splash even with --message/--progress
";

#[derive(Debug, Default, PartialEq)]
struct Opts {
    mode: Option<Mode>,
    message: Option<String>,
    progress: Option<String>,
    quit: bool,
    retain: bool,
    daemon: bool,
    timeout: Option<f64>,
    render: Option<(String, i32, i32)>,
    frame: Option<f64>,
}

fn parse_size(s: &str) -> Option<(i32, i32)> {
    let (w, h) = s.split_once('x')?;
    let (w, h): (i32, i32) = (w.parse().ok()?, h.parse().ok()?);
    if (16..=16384).contains(&w) && (16..=16384).contains(&h) {
        Some((w, h))
    } else {
        None
    }
}

fn parse_args(args: &[String]) -> Result<Opts, String> {
    let mut o = Opts::default();
    let mut i = 0;
    while i < args.len() {
        let (name, inline) = match args[i].split_once('=') {
            Some((n, v)) if n.starts_with("--") => (n.to_string(), Some(v.to_string())),
            _ => (args[i].clone(), None),
        };
        let mut value = |what: &str| -> Result<String, String> {
            if let Some(v) = &inline {
                return Ok(v.clone());
            }
            i += 1;
            args.get(i).cloned().ok_or(format!("{what} needs a value"))
        };
        match name.as_str() {
            "--mode" => {
                let v = value("--mode")?;
                o.mode = Some(Mode::parse(&v).ok_or(format!("unknown mode: {v}"))?);
            }
            "--message" => o.message = Some(value("--message")?),
            "--progress" => {
                let v = value("--progress")?;
                let off = matches!(v.trim(), "" | "none" | "off" | "-1");
                if !off && control::parse_progress(&v).is_none() {
                    return Err(format!("bad progress: {v}"));
                }
                o.progress = Some(if off { String::new() } else { v });
            }
            "--timeout" => {
                let v = value("--timeout")?;
                let t: f64 = v.parse().map_err(|_| format!("bad timeout: {v}"))?;
                if !(t >= 0.0 && t.is_finite()) {
                    return Err(format!("bad timeout: {v}"));
                }
                o.timeout = Some(t);
            }
            "--frame" => {
                let v = value("--frame")?;
                o.frame = Some(v.parse().map_err(|_| format!("bad frame: {v}"))?);
            }
            "--render-to" => {
                let file = value("--render-to")?;
                i += 1;
                let size = args.get(i).ok_or("--render-to needs FILE WIDTHxHEIGHT")?;
                let (w, h) = parse_size(size).ok_or(format!("bad size: {size}"))?;
                o.render = Some((file, w, h));
            }
            "--quit" => o.quit = true,
            "--retain" | "--retain-splash" => o.retain = true,
            "--daemon" => o.daemon = true,
            _ => return Err(format!("unknown argument: {}", args[i])),
        }
        i += 1;
    }
    Ok(o)
}

impl Opts {
    /// Only telling the running splash something?
    fn is_client(&self) -> bool {
        !self.daemon
            && self.render.is_none()
            && self.mode.is_none()
            && (self.quit || self.message.is_some() || self.progress.is_some())
    }

    fn state(&self) -> State {
        let mut s = State::new(self.mode.unwrap_or(Mode::Boot));
        if let Some(m) = &self.message {
            s.message = control::parse_message(m);
        }
        s.progress = self.progress.as_deref().and_then(control::parse_progress);
        s
    }
}

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if args.iter().any(|a| a == "--help" || a == "-h") {
        print!("{USAGE}");
        return;
    }
    if args.iter().any(|a| a == "--version") {
        println!("portals-splash {}", env!("CARGO_PKG_VERSION"));
        return;
    }
    let o = match parse_args(&args) {
        Ok(o) => o,
        Err(e) => {
            eprintln!("portals-splash: {e}\n{USAGE}");
            std::process::exit(2);
        }
    };
    let rc = if let Some((file, w, h)) = &o.render {
        render(&o, file, *w, *h)
    } else if o.is_client() {
        client(&o)
    } else {
        daemon(&o)
    };
    std::process::exit(rc);
}

// ------------------------------------------------------------------ render ---

fn draw_frame(state: &State, w: i32, h: i32, t: f64, font: &Font) -> Canvas {
    let l = scene::layout(w, h, state);
    let mut c = Canvas::new(w, h);
    scene::draw_static(&mut c, &l, state, font);
    scene::draw_spinner(&mut c, &l, t);
    c
}

fn render(o: &Opts, file: &str, w: i32, h: i32) -> i32 {
    let t = o.frame.unwrap_or(80.0) / 60.0;
    let c = draw_frame(&o.state(), w, h, t, &Font::embedded());
    match std::fs::write(file, png::encode(w as u32, h as u32, &c.px)) {
        Ok(()) => 0,
        Err(e) => {
            eprintln!("portals-splash: {file}: {e}");
            1
        }
    }
}

// ------------------------------------------------------------------ client ---

fn wait_gone(pid: i32, limit: Duration) -> bool {
    let end = Instant::now() + limit;
    while sys::alive(pid) {
        if Instant::now() > end {
            return false;
        }
        std::thread::sleep(Duration::from_millis(20));
    }
    true
}

fn client(o: &Opts) -> i32 {
    let dir = control::dir();
    let report = |r: std::io::Result<()>| {
        if let Err(e) = r {
            eprintln!("portals-splash: {}: {e}", dir.display());
        }
    };
    if let Some(m) = &o.message {
        report(control::write(&dir, "message", m));
    }
    if let Some(p) = &o.progress {
        report(control::write(&dir, "progress", p));
    }
    if o.quit {
        if let Some(pid) = control::running(&dir) {
            report(control::write(&dir, "quit", if o.retain { "retain" } else { "" }));
            if !wait_gone(pid, Duration::from_secs(3)) {
                sys::terminate(pid);
                wait_gone(pid, Duration::from_secs(2));
            }
        }
    }
    0 // callers (boot, updates) must never fail because of the splash
}

// ------------------------------------------------------------------ daemon ---

/// The text console: switched to graphics mode while the splash shows, so
/// kernel and systemd messages and the cursor do not draw over it.
struct Console {
    file: Option<File>,
}

enum Grab {
    Got(Console),
    Busy, // another program already draws (X, Wayland, another splash)
}

impl Console {
    fn grab(force: bool) -> Grab {
        let default = if std::env::var_os("PORTALS_SPLASH_FBINFO").is_some() { "none" } else { "/dev/tty0" };
        let path = std::env::var("PORTALS_SPLASH_TTY").unwrap_or_else(|_| default.into());
        if path == "none" {
            return Grab::Got(Console { file: None });
        }
        let file = match OpenOptions::new().read(true).write(true).custom_flags(sys::O_NOCTTY).open(&path) {
            Ok(f) => f,
            Err(_) => return Grab::Got(Console { file: None }),
        };
        let mut mode: c_int = sys::KD_TEXT;
        let fd = file.as_raw_fd();
        if unsafe { sys::ioctl(fd, sys::KDGETMODE, &mut mode as *mut c_int) } != 0 {
            return Grab::Got(Console { file: None }); // not a virtual terminal
        }
        if mode == sys::KD_GRAPHICS && !force {
            return Grab::Busy;
        }
        unsafe { sys::ioctl(fd, sys::KDSETMODE, sys::KD_GRAPHICS as std::os::raw::c_ulong) };
        Grab::Got(Console { file: Some(file) })
    }

    /// Back to text mode unless `retain`. With `blank`, the console's text
    /// (a getty prompt, early messages) is cleared first, so handing over to
    /// the login screen does not flash old text.
    fn release(self, retain: bool, blank: bool) {
        if let Some(mut f) = self.file {
            if !retain {
                if blank {
                    use std::io::Write;
                    let _ = f.write_all(b"\x1b[2J\x1b[3J\x1b[H");
                }
                unsafe { sys::ioctl(f.as_raw_fd(), sys::KDSETMODE, sys::KD_TEXT as std::os::raw::c_ulong) };
            }
        }
    }
}

fn open_fb(wait: Duration) -> Option<Framebuffer> {
    // PORTALS_SPLASH_FB_WAIT_MS: how long to wait for /dev/fb0 (tests)
    let wait = std::env::var("PORTALS_SPLASH_FB_WAIT_MS")
        .ok()
        .and_then(|v| v.parse().ok())
        .map(Duration::from_millis)
        .unwrap_or(wait);
    let path = std::env::var("PORTALS_SPLASH_FB").unwrap_or_else(|_| "/dev/fb0".into());
    let fake = std::env::var("PORTALS_SPLASH_FBINFO").ok();
    let end = Instant::now() + wait;
    loop {
        let r = match &fake {
            Some(info) => Framebuffer::open_fake(&path, info),
            None => Framebuffer::open(&path),
        };
        match r {
            Ok(f) => return Some(f),
            Err(_) if Instant::now() < end && !sys::stopped() && fake.is_none() => {
                std::thread::sleep(Duration::from_millis(100))
            }
            Err(_) => return None,
        }
    }
}

fn daemon(o: &Opts) -> i32 {
    sys::catch_signals();
    let dir = control::dir();
    let mode = o.mode.unwrap_or(Mode::Boot);
    if std::fs::create_dir_all(&dir).is_err() {
        return 0;
    }
    if mode == Mode::Boot && dir.join("boot-done").exists() {
        return 0; // this boot's start-up screen is over
    }
    if let Some(pid) = control::running(&dir) {
        if mode == Mode::Boot {
            return 0;
        }
        // shutting down: the start-up splash makes way
        let _ = control::write(&dir, "quit", "");
        if !wait_gone(pid, Duration::from_secs(2)) {
            sys::terminate(pid);
            wait_gone(pid, Duration::from_secs(1));
        }
    }
    control::remove(&dir, "quit");
    if mode != Mode::Boot {
        control::remove(&dir, "message");
        control::remove(&dir, "progress");
    }
    if let Some(m) = &o.message {
        let _ = control::write(&dir, "message", m);
    }
    if let Some(p) = &o.progress {
        let _ = control::write(&dir, "progress", p);
    }
    // Booted to install updates (systemd.offline-updates): say so from the start.
    if mode == Mode::Boot
        && Path::new("/system-update").symlink_metadata().is_ok()
        && control::read(&dir, "progress").is_none()
    {
        let _ = control::write(&dir, "progress", "0");
    }
    let me = std::process::id().to_string();
    let _ = control::write(&dir, "pid", &me);

    let rc = run(o, mode, &dir);

    if control::read(&dir, "pid").as_deref() == Some(me.as_str()) {
        control::remove(&dir, "pid");
    }
    control::remove(&dir, "quit");
    if mode == Mode::Boot {
        let _ = control::write(&dir, "boot-done", "");
    }
    rc
}

fn run(o: &Opts, mode: Mode, dir: &Path) -> i32 {
    let Some(mut fb) = open_fb(FB_WAIT) else { return 0 };
    let console = match Console::grab(mode != Mode::Boot) {
        Grab::Got(c) => c,
        Grab::Busy => return 0,
    };
    let font = Font::embedded();
    let mut state = State::new(mode);
    control::load(dir, &mut state);
    let mut canvas = Canvas::new(fb.width, fb.height);
    let mut layout = scene::layout(fb.width, fb.height, &state);
    let start = Instant::now();
    let redraw = |c: &mut Canvas, l: &scene::Layout, s: &State, fb: &mut Framebuffer| {
        scene::draw_static(c, l, s, &font);
        scene::draw_spinner(c, l, start.elapsed().as_secs_f64());
        fb.present(c, Rect::new(0, 0, c.width, c.height));
    };
    redraw(&mut canvas, &layout, &state, &mut fb);

    let timeout = o.timeout.unwrap_or(DEFAULT_TIMEOUT);
    let mut last_change = start;
    let mut stamp = control::stamp(dir);
    let mut next = Instant::now();
    let mut n: u64 = 0;
    // (retain the picture and graphics mode, clear the console text)
    let (retain, blank) = loop {
        if sys::stopped() {
            // at shutdown nothing comes after us: keep the picture
            break (o.retain || mode != Mode::Boot, true);
        }
        n += 1;
        let s = control::stamp(dir);
        if s != stamp || n % 60 == 0 {
            stamp = s;
            if let Some(r) = control::quit_requested(dir) {
                break (r || o.retain, true);
            }
            if control::load(dir, &mut state) {
                last_change = Instant::now();
                layout = scene::layout(fb.width, fb.height, &state);
                redraw(&mut canvas, &layout, &state, &mut fb);
            }
        }
        if n % 30 == 0 && !fb.still_valid() {
            // The graphics driver changed (simpledrm -> the real one): wait
            // for the new /dev/fb0 and start drawing there.
            drop(fb);
            match open_fb(FB_WAIT) {
                Some(f) => fb = f,
                None => break (false, false),
            }
            canvas = Canvas::new(fb.width, fb.height);
            layout = scene::layout(fb.width, fb.height, &state);
            redraw(&mut canvas, &layout, &state, &mut fb);
        }
        let (limit, since) = if state.progress.is_some() {
            (UPDATE_TIMEOUT.max(timeout), last_change)
        } else {
            (timeout, start)
        };
        if limit > 0.0 && since.elapsed().as_secs_f64() > limit {
            // something went wrong (no login screen came): show the console
            break (false, false);
        }
        scene::draw_spinner(&mut canvas, &layout, start.elapsed().as_secs_f64());
        fb.present(&canvas, layout.spinner_rect());

        next += FRAME;
        let now = Instant::now();
        if next < now {
            next = now;
        } else {
            std::thread::sleep(next - now);
        }
    };
    console.release(retain, blank);
    0
}

#[cfg(test)]
mod tests {
    use super::*;

    fn args(s: &[&str]) -> Vec<String> {
        s.iter().map(|x| x.to_string()).collect()
    }

    #[test]
    fn command_lines() {
        let o = parse_args(&args(&[])).unwrap();
        assert!(!o.is_client());
        let o = parse_args(&args(&["--message", "Hi"])).unwrap();
        assert!(o.is_client());
        assert_eq!(o.message.as_deref(), Some("Hi"));
        let o = parse_args(&args(&["--progress=30"])).unwrap();
        assert!(o.is_client());
        assert_eq!(o.state().progress, Some(30));
        let o = parse_args(&args(&["--progress", "none"])).unwrap();
        assert_eq!(o.progress.as_deref(), Some(""));
        assert_eq!(o.state().progress, None);
        let o = parse_args(&args(&["--quit", "--retain"])).unwrap();
        assert!(o.is_client() && o.quit && o.retain);
        let o = parse_args(&args(&["--mode", "reboot", "--message", "x"])).unwrap();
        assert!(!o.is_client(), "a mode means: run the splash");
        assert_eq!(o.mode, Some(Mode::Reboot));
        let o = parse_args(&args(&["--daemon", "--progress", "5"])).unwrap();
        assert!(!o.is_client());
        let o = parse_args(&args(&["--render-to", "a.png", "800x600", "--frame", "12"])).unwrap();
        assert_eq!(o.render, Some(("a.png".into(), 800, 600)));
        assert_eq!(o.frame, Some(12.0));
        assert_eq!(parse_args(&args(&["--timeout", "0"])).unwrap().timeout, Some(0.0));
        assert!(parse_args(&args(&["--timeout", "-3"])).is_err());
        assert!(parse_args(&args(&["--progress", "lots"])).is_err());
        assert!(parse_args(&args(&["--mode", "sleep"])).is_err());
        assert!(parse_args(&args(&["--message"])).is_err());
        assert!(parse_args(&args(&["--render-to", "a.png", "800"])).is_err());
        assert!(parse_args(&args(&["--bogus"])).is_err());
    }

    #[test]
    fn frames_draw_quickly_enough_for_60_fps() {
        let font = Font::embedded();
        let s = State::new(Mode::Boot);
        let l = scene::layout(3840, 2160, &s);
        let mut c = Canvas::new(3840, 2160);
        let t0 = Instant::now();
        for k in 0..60 {
            scene::draw_spinner(&mut c, &l, k as f64 / 60.0);
        }
        // a debug build is much slower; this only catches gross mistakes
        assert!(t0.elapsed() < Duration::from_secs(if cfg!(debug_assertions) { 5 } else { 1 }));
        let _ = draw_frame(&s, 1024, 768, 0.5, &font);
    }
}
