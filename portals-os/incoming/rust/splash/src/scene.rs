//! What is on the screen and where: the logo, the ring of spinning dots and
//! up to two lines of text, laid out for any screen size.
//!
//! Start-up: the logo a little above the middle, the dots below it.
//! Updates, restarting, shutting down: no logo; the dots in the middle and
//! the text under them, like Windows.
use crate::draw::{Canvas, Rect, Rgb, BG, CREAM, MUTED};
use crate::font::Font;
use std::f64::consts::PI;

// The spinner, in frames of 1/50 s: the same numbers as the Plymouth theme
// (portals.script) and portals.boot.assets SPINNER_*.
pub const DOTS: usize = 6;
pub const PERIOD: f64 = 110.0; // frames per turn (2.2 s)
pub const DELAY: f64 = 7.0; // frames between dots
pub const EASE: f64 = 0.14; // how much the dots slow down at the top
pub const FRAMES_PER_SECOND: f64 = 50.0;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Mode {
    Boot,
    Reboot,
    Poweroff,
}

impl Mode {
    pub fn parse(s: &str) -> Option<Mode> {
        match s {
            "boot" | "start" => Some(Mode::Boot),
            "reboot" | "restart" | "kexec" => Some(Mode::Reboot),
            "poweroff" | "shutdown" | "halt" => Some(Mode::Poweroff),
            _ => None,
        }
    }
}

#[derive(Clone, Debug, PartialEq)]
pub struct State {
    pub mode: Mode,
    /// From --message: up to two lines; the second is drawn dimmer.
    pub message: Vec<String>,
    /// From --progress: an offline update is being installed.
    pub progress: Option<u8>,
}

impl State {
    pub fn new(mode: Mode) -> State {
        State { mode, message: Vec::new(), progress: None }
    }

    pub fn shows_logo(&self) -> bool {
        self.mode == Mode::Boot && self.progress.is_none()
    }

    /// The lines of text to draw, with their colours.
    pub fn lines(&self) -> Vec<(String, Rgb)> {
        let texts: Vec<String> = if !self.message.is_empty() {
            self.message.clone()
        } else if let Some(p) = self.progress {
            vec![format!("Working on updates {p}%"), "Don\u{2019}t turn off your computer".into()]
        } else {
            match self.mode {
                Mode::Boot => vec![],
                Mode::Reboot => vec!["Restarting".into()],
                Mode::Poweroff => vec!["Shutting down".into()],
            }
        };
        texts
            .into_iter()
            .enumerate()
            .map(|(i, t)| (t, if i == 0 { CREAM } else { MUTED }))
            .collect()
    }
}

/// Where the dots are `t` seconds in (centre cx,cy, ring radius in pixels).
pub fn spinner_positions(t: f64, cx: f64, cy: f64, radius: f64) -> [(f64, f64); DOTS] {
    let frame = t * FRAMES_PER_SECOND;
    let mut out = [(0.0, 0.0); DOTS];
    for (i, p) in out.iter_mut().enumerate() {
        let u = ((frame - i as f64 * DELAY) / PERIOD).rem_euclid(1.0);
        let a = 2.0 * PI * (u - EASE * (2.0 * PI * u).sin());
        *p = (cx + radius * a.sin(), cy - radius * a.cos());
    }
    out
}

#[derive(Clone, Debug, PartialEq)]
pub struct Layout {
    pub width: i32,
    pub height: i32,
    /// top-left x, y and size of the logo box (start.svg's 64x64 view box)
    pub logo: Option<(f64, f64, f64)>,
    pub cx: f64,
    pub cy: f64,
    pub radius: f64,
    pub dot: f64, // dot radius
    pub text_top: f64,
    pub text_px: f64,
    pub line_height: f64,
}

pub fn layout(width: i32, height: i32, state: &State) -> Layout {
    let (w, h) = (width as f64, height as f64);
    // Size things by the height, but not wider than a 4:3 screen allows
    // (portrait and very narrow screens).
    let base = h.min(w * 0.75).max(1.0);
    let radius = (base * 0.022).max(12.0).round();
    let dot = (radius * 0.13).max(1.8);
    let logo = if state.shows_logo() {
        // the tile is 56/64 of the box: about 1/7.5 of the screen height
        let size = (base * 0.152).round();
        Some(((w / 2.0 - size / 2.0).round(), (h * 0.42 - size / 2.0).round(), size))
    } else {
        None
    };
    let cx = (w / 2.0).round();
    let cy = (h * if logo.is_some() { 0.75 } else { 0.45 }).round();
    let text_px = (base * 0.0215).clamp(13.0, 64.0);
    Layout {
        width,
        height,
        logo,
        cx,
        cy,
        radius,
        dot,
        text_top: (cy + radius + dot + base * 0.045).round(),
        text_px,
        line_height: (text_px * 1.55).round(),
    }
}

impl Layout {
    /// Everything the dots can touch.
    pub fn spinner_rect(&self) -> Rect {
        let r = self.radius + self.dot + 2.0;
        Rect::around(self.cx - r, self.cy - r, self.cx + r, self.cy + r).clip(self.width, self.height)
    }
}

/// The whole picture except the dots.
pub fn draw_static(c: &mut Canvas, l: &Layout, state: &State, font: &Font) {
    c.fill(Rect::new(0, 0, c.width, c.height), BG);
    if let Some((x, y, size)) = l.logo {
        c.logo(x, y, size);
    }
    let mut y = l.text_top;
    for (text, colour) in state.lines() {
        let m = font.render(&text, l.text_px);
        let x = (l.width - m.width) / 2;
        c.mask(&m, x.max(0), y as i32, colour);
        y += l.line_height;
    }
}

/// The dots at `t` seconds (the area under them is cleared first).
pub fn draw_spinner(c: &mut Canvas, l: &Layout, t: f64) {
    c.fill(l.spinner_rect(), BG);
    for (x, y) in spinner_positions(t, l.cx, l.cy, l.radius) {
        c.disc(x, y, l.dot, CREAM);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn close(a: (f64, f64), b: (f64, f64)) -> bool {
        (a.0 - b.0).abs() < 1e-6 && (a.1 - b.1).abs() < 1e-6
    }

    #[test]
    fn spinner_starts_at_the_top_and_turns_clockwise() {
        let p = spinner_positions(0.0, 100.0, 100.0, 20.0);
        assert!(close(p[0], (100.0, 80.0)), "{:?}", p[0]);
        // a quarter turn later (eased: past 3 o'clock is reached a bit after)
        let q = spinner_positions(PERIOD / 4.0 / FRAMES_PER_SECOND, 100.0, 100.0, 20.0);
        assert!(q[0].0 > 100.0, "moves right (clockwise) first: {:?}", q[0]);
        // after a full turn it is back
        let full = spinner_positions(PERIOD / FRAMES_PER_SECOND, 100.0, 100.0, 20.0);
        assert!(close(full[0], p[0]));
    }

    #[test]
    fn dots_stay_on_the_ring_and_follow_each_other() {
        for k in 0..200 {
            let t = k as f64 * 0.013;
            let p = spinner_positions(t, 50.0, 60.0, 15.0);
            for (x, y) in p {
                let r = ((x - 50.0).powi(2) + (y - 60.0).powi(2)).sqrt();
                assert!((r - 15.0).abs() < 1e-9);
            }
        }
        // dot i is where dot 0 was DELAY frames earlier
        let t = 1.234;
        let now = spinner_positions(t, 0.0, 0.0, 10.0);
        let before = spinner_positions(t - 3.0 * DELAY / FRAMES_PER_SECOND, 0.0, 0.0, 10.0);
        assert!(close(now[3], before[0]));
    }

    #[test]
    fn dots_are_slow_at_the_top_fast_at_the_bottom() {
        let speed = |u: f64| {
            let dt = 0.001;
            let t = u * PERIOD / FRAMES_PER_SECOND;
            let a = spinner_positions(t, 0.0, 0.0, 1.0)[0];
            let b = spinner_positions(t + dt, 0.0, 0.0, 1.0)[0];
            ((b.0 - a.0).powi(2) + (b.1 - a.1).powi(2)).sqrt() / dt
        };
        assert!(speed(0.5) > 5.0 * speed(0.0));
    }

    #[test]
    fn layout_scales_with_the_screen() {
        let s = State::new(Mode::Boot);
        let a = layout(1920, 1080, &s);
        let b = layout(3840, 2160, &s);
        let (_, _, la) = a.logo.unwrap();
        let (_, _, lb) = b.logo.unwrap();
        assert!((lb / la - 2.0).abs() < 0.02);
        assert!(la > 1080.0 / 9.0 && la < 1080.0 / 5.0);
        assert_eq!(a.cx, 960.0);
        assert!(a.cy > 1080.0 * 0.7);
        // the logo is above the dots, the text below
        let (_, ly, ls) = a.logo.unwrap();
        assert!(ly + ls < a.cy - a.radius);
        assert!(a.text_top > a.cy + a.radius + a.dot);
        // nothing static is inside the dots' area
        let r = a.spinner_rect();
        assert!(((r.y + r.h) as f64) <= a.text_top);
        assert!((r.y as f64) > ly + ls);
        // tiny screens still get usable sizes
        let t = layout(640, 480, &s);
        assert!(t.radius >= 12.0 && t.text_px >= 13.0);
        // portrait
        let p = layout(1080, 1920, &s);
        assert!(p.logo.unwrap().2 < 1080.0 * 0.2);
    }

    #[test]
    fn update_and_shutdown_screens_have_no_logo() {
        let mut s = State::new(Mode::Boot);
        s.progress = Some(30);
        let l = layout(1920, 1080, &s);
        assert!(l.logo.is_none());
        assert_eq!(l.cy, (1080.0f64 * 0.45).round());
        assert_eq!(s.lines()[0].0, "Working on updates 30%");
        assert_eq!(s.lines()[1].0, "Don\u{2019}t turn off your computer");
        assert!(layout(1920, 1080, &State::new(Mode::Reboot)).logo.is_none());
        assert_eq!(State::new(Mode::Reboot).lines()[0].0, "Restarting");
        assert_eq!(State::new(Mode::Poweroff).lines()[0].0, "Shutting down");
        assert!(State::new(Mode::Boot).lines().is_empty());
        // a message wins over the default text
        s.message = vec!["Undoing changes".into()];
        assert_eq!(s.lines().len(), 1);
    }

    #[test]
    fn modes() {
        assert_eq!(Mode::parse("shutdown"), Some(Mode::Poweroff));
        assert_eq!(Mode::parse("reboot"), Some(Mode::Reboot));
        assert_eq!(Mode::parse("boot"), Some(Mode::Boot));
        assert_eq!(Mode::parse("x"), None);
    }

    #[test]
    fn spinner_drawing_stays_in_its_rect() {
        let font = Font::embedded();
        let s = State::new(Mode::Boot);
        let l = layout(800, 600, &s);
        let mut c = Canvas::new(800, 600);
        draw_static(&mut c, &l, &s, &font);
        let before = c.px.clone();
        draw_spinner(&mut c, &l, 0.7);
        let r = l.spinner_rect();
        let mut changed = 0;
        for y in 0..600 {
            for x in 0..800 {
                let i = (y * 800 + x) as usize;
                if c.px[i] != before[i] {
                    changed += 1;
                    assert!(x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h);
                }
            }
        }
        assert!(changed > 6 * 10);
    }
}
