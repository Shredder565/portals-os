//! Drawing into an in-memory picture (0x00RRGGBB per pixel): rectangles,
//! anti-aliased dots, the Portals logo (from the geometry of
//! share/theme/start.svg, drawn with signed distances so it is sharp at any
//! size) and 8-bit coverage masks (text).

pub type Rgb = u32;

pub const fn rgb(r: u8, g: u8, b: u8) -> Rgb {
    ((r as u32) << 16) | ((g as u32) << 8) | b as u32
}

// Brand colours (Portals Autumn); the same as portals/lib/portals/boot/assets.py.
pub const BG: Rgb = rgb(0x1A, 0x0F, 0x08);
pub const PUMPKIN_LIGHT: Rgb = rgb(0xF5, 0x9A, 0x45);
pub const PUMPKIN_DARK: Rgb = rgb(0xD9, 0x64, 0x0F);
pub const CREAM: Rgb = rgb(0xFF, 0xF4, 0xE6);
pub const DOOR: Rgb = rgb(0x7A, 0x3E, 0x12);
pub const MUTED: Rgb = rgb(0xC9, 0xA2, 0x7E);

#[derive(Clone, Copy, Debug, PartialEq, Eq, Default)]
pub struct Rect {
    pub x: i32,
    pub y: i32,
    pub w: i32,
    pub h: i32,
}

impl Rect {
    pub fn new(x: i32, y: i32, w: i32, h: i32) -> Rect {
        Rect { x, y, w: w.max(0), h: h.max(0) }
    }
    pub fn is_empty(&self) -> bool {
        self.w <= 0 || self.h <= 0
    }
    /// The part inside a width x height picture.
    pub fn clip(&self, width: i32, height: i32) -> Rect {
        let x0 = self.x.max(0);
        let y0 = self.y.max(0);
        let x1 = (self.x + self.w).min(width);
        let y1 = (self.y + self.h).min(height);
        Rect::new(x0, y0, x1 - x0, y1 - y0)
    }
    /// Smallest rectangle around x0,y0 - x1,y1 (floats, rounded outwards).
    pub fn around(x0: f64, y0: f64, x1: f64, y1: f64) -> Rect {
        let (a, b) = (x0.floor() as i32, y0.floor() as i32);
        Rect::new(a, b, x1.ceil() as i32 - a, y1.ceil() as i32 - b)
    }
}

pub fn mix(a: Rgb, b: Rgb, t: f64) -> Rgb {
    let t = t.clamp(0.0, 1.0);
    let ch = |s: u32| {
        let x = ((a >> s) & 0xFF) as f64;
        let y = ((b >> s) & 0xFF) as f64;
        ((x + (y - x) * t).round() as u32) << s
    };
    ch(16) | ch(8) | ch(0)
}

/// Coverage of a pixel whose centre is `d` pixels outside an edge.
pub fn coverage(d: f64) -> f64 {
    (0.5 - d).clamp(0.0, 1.0)
}

pub struct Canvas {
    pub width: i32,
    pub height: i32,
    pub px: Vec<Rgb>,
}

impl Canvas {
    pub fn new(width: i32, height: i32) -> Canvas {
        Canvas { width, height, px: vec![BG; (width.max(0) * height.max(0)) as usize] }
    }

    #[cfg(test)]
    pub fn get(&self, x: i32, y: i32) -> Rgb {
        self.px[(y * self.width + x) as usize]
    }

    pub fn fill(&mut self, r: Rect, c: Rgb) {
        let r = r.clip(self.width, self.height);
        for y in r.y..r.y + r.h {
            let row = (y * self.width) as usize;
            self.px[row + r.x as usize..row + (r.x + r.w) as usize].fill(c);
        }
    }

    fn blend(&mut self, x: i32, y: i32, c: Rgb, a: f64) {
        if a <= 0.0 {
            return;
        }
        let i = (y * self.width + x) as usize;
        self.px[i] = if a >= 1.0 { c } else { mix(self.px[i], c, a) };
    }

    /// An anti-aliased filled circle (centre and radius in pixels, any fraction).
    pub fn disc(&mut self, cx: f64, cy: f64, r: f64, c: Rgb) {
        let b = Rect::around(cx - r - 1.0, cy - r - 1.0, cx + r + 1.0, cy + r + 1.0)
            .clip(self.width, self.height);
        for y in b.y..b.y + b.h {
            for x in b.x..b.x + b.w {
                let d = ((x as f64 + 0.5 - cx).powi(2) + (y as f64 + 0.5 - cy).powi(2)).sqrt() - r;
                self.blend(x, y, c, coverage(d));
            }
        }
    }

    /// The Portals logo (start.svg, viewBox 0 0 64 64) in a size x size box
    /// whose top-left corner is x0,y0.
    pub fn logo(&mut self, x0: f64, y0: f64, size: f64) {
        let k = size / 64.0; // pixels per svg unit
        let b = Rect::around(x0, y0, x0 + size, y0 + size).clip(self.width, self.height);
        for y in b.y..b.y + b.h {
            for x in b.x..b.x + b.w {
                let u = (x as f64 + 0.5 - x0) / k;
                let v = (y as f64 + 0.5 - y0) / k;
                // tile: rounded rectangle 4..60 radius 14, gradient top to bottom
                let a = coverage(rounded_box(u, v, 4.0, 4.0, 60.0, 60.0, 14.0) * k);
                if a > 0.0 {
                    let grad = mix(PUMPKIN_LIGHT, PUMPKIN_DARK, (v - 4.0) / 56.0);
                    self.blend(x, y, grad, a);
                }
                // M20 50 V28 a12 12 0 0 1 24 0 V50 Z
                self.blend(x, y, CREAM, coverage(arch(u, v, 20.0, 44.0, 28.0, 12.0, 50.0) * k));
                // M26 50 V30 a6 6 0 0 1 12 0 V50 Z
                self.blend(x, y, DOOR, coverage(arch(u, v, 26.0, 38.0, 30.0, 6.0, 50.0) * k));
            }
        }
    }

    /// Paint `c` through an 8-bit coverage mask placed at x,y.
    pub fn mask(&mut self, m: &Mask, x: i32, y: i32, c: Rgb) {
        let r = Rect::new(x, y, m.width, m.height).clip(self.width, self.height);
        for py in r.y..r.y + r.h {
            for px in r.x..r.x + r.w {
                let a = m.data[((py - y) * m.width + (px - x)) as usize];
                if a > 0 {
                    self.blend(px, py, c, a as f64 / 255.0);
                }
            }
        }
    }
}

/// Signed distance from u,v to a box x0,y0 - x1,y1 with rounded corners.
pub fn rounded_box(u: f64, v: f64, x0: f64, y0: f64, x1: f64, y1: f64, r: f64) -> f64 {
    let hx = (x1 - x0) / 2.0 - r;
    let hy = (y1 - y0) / 2.0 - r;
    let qx = (u - (x0 + x1) / 2.0).abs() - hx;
    let qy = (v - (y0 + y1) / 2.0).abs() - hy;
    let outside = (qx.max(0.0).powi(2) + qy.max(0.0).powi(2)).sqrt();
    outside + qx.max(qy).min(0.0) - r
}

/// Signed distance to a doorway: a box from x0 to x1 and from `spring` down
/// to `bottom`, with a half circle of radius r on top.
pub fn arch(u: f64, v: f64, x0: f64, x1: f64, spring: f64, r: f64, bottom: f64) -> f64 {
    let body = rounded_box(u, v, x0, spring, x1, bottom, 0.0);
    let top = ((u - (x0 + x1) / 2.0).powi(2) + (v - spring).powi(2)).sqrt() - r;
    body.min(top)
}

/// 8-bit coverage (0 = nothing, 255 = full).
#[derive(Clone, Debug, PartialEq)]
pub struct Mask {
    pub width: i32,
    pub height: i32,
    pub data: Vec<u8>,
}

impl Mask {
    pub fn new(width: i32, height: i32) -> Mask {
        Mask { width, height, data: vec![0; (width.max(0) * height.max(0)) as usize] }
    }

    /// Resized to width x height: area average when shrinking (smooth text),
    /// bilinear when growing.
    pub fn resize(&self, width: i32, height: i32) -> Mask {
        let mut out = Mask::new(width, height);
        if self.width == 0 || self.height == 0 || width == 0 || height == 0 {
            return out;
        }
        let sx = self.width as f64 / width as f64;
        let sy = self.height as f64 / height as f64;
        for y in 0..height {
            for x in 0..width {
                let v = if sx >= 1.0 && sy >= 1.0 {
                    self.area(x as f64 * sx, y as f64 * sy, sx, sy)
                } else {
                    self.bilinear((x as f64 + 0.5) * sx - 0.5, (y as f64 + 0.5) * sy - 0.5)
                };
                out.data[(y * width + x) as usize] = v.round().clamp(0.0, 255.0) as u8;
            }
        }
        out
    }

    /// Coverage at x,y; outside the mask: the nearest edge pixel.
    fn at(&self, x: i32, y: i32) -> f64 {
        let x = x.clamp(0, self.width - 1);
        let y = y.clamp(0, self.height - 1);
        self.data[(y * self.width + x) as usize] as f64
    }

    fn area(&self, x0: f64, y0: f64, w: f64, h: f64) -> f64 {
        let (x1, y1) = (x0 + w, y0 + h);
        let mut sum = 0.0;
        let mut y = y0.floor() as i32;
        while (y as f64) < y1 {
            let fy = (y1.min(y as f64 + 1.0) - y0.max(y as f64)).max(0.0);
            let mut x = x0.floor() as i32;
            while (x as f64) < x1 {
                let fx = (x1.min(x as f64 + 1.0) - x0.max(x as f64)).max(0.0);
                sum += self.at(x, y) * fx * fy;
                x += 1;
            }
            y += 1;
        }
        sum / (w * h)
    }

    fn bilinear(&self, x: f64, y: f64) -> f64 {
        let (x0, y0) = (x.floor(), y.floor());
        let (fx, fy) = (x - x0, y - y0);
        let (x0, y0) = (x0 as i32, y0 as i32);
        let top = self.at(x0, y0) * (1.0 - fx) + self.at(x0 + 1, y0) * fx;
        let bot = self.at(x0, y0 + 1) * (1.0 - fx) + self.at(x0 + 1, y0 + 1) * fx;
        top * (1.0 - fy) + bot * fy
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn mixing() {
        assert_eq!(mix(0x000000, 0xFFFFFF, 0.0), 0x000000);
        assert_eq!(mix(0x000000, 0xFFFFFF, 1.0), 0xFFFFFF);
        assert_eq!(mix(0x000000, 0xFF8000, 0.5), 0x804000);
        assert_eq!(mix(BG, CREAM, 2.0), CREAM);
    }

    #[test]
    fn coverage_is_a_half_on_the_edge() {
        assert_eq!(coverage(0.0), 0.5);
        assert_eq!(coverage(-1.0), 1.0);
        assert_eq!(coverage(1.0), 0.0);
    }

    #[test]
    fn rect_clipping() {
        assert_eq!(Rect::new(-5, -5, 10, 10).clip(100, 100), Rect::new(0, 0, 5, 5));
        assert!(Rect::new(200, 0, 10, 10).clip(100, 100).is_empty());
        assert_eq!(Rect::around(1.5, 2.5, 3.2, 4.0), Rect::new(1, 2, 3, 2));
    }

    #[test]
    fn distances() {
        // centre of the tile is inside, far corner is outside, the rounded
        // corner cuts the square corner off
        assert!(rounded_box(32.0, 32.0, 4.0, 4.0, 60.0, 60.0, 14.0) < 0.0);
        assert!((rounded_box(32.0, 2.0, 4.0, 4.0, 60.0, 60.0, 14.0) - 2.0).abs() < 1e-9);
        assert!(rounded_box(5.0, 5.0, 4.0, 4.0, 60.0, 60.0, 14.0) > 0.0);
        // the arch: the top of the half circle is at 28 - 12 = 16
        assert!((arch(32.0, 16.0, 20.0, 44.0, 28.0, 12.0, 50.0)).abs() < 1e-9);
        assert!(arch(32.0, 40.0, 20.0, 44.0, 28.0, 12.0, 50.0) < 0.0);
        assert!(arch(21.0, 17.0, 20.0, 44.0, 28.0, 12.0, 50.0) > 0.0);
    }

    #[test]
    fn disc_is_round_and_smooth() {
        let mut c = Canvas::new(20, 20);
        c.disc(10.0, 10.0, 5.0, CREAM);
        assert_eq!(c.get(10, 10), CREAM);
        assert_eq!(c.get(0, 0), BG);
        // an edge pixel is in between
        let edge = c.get(14, 10);
        assert!(edge != BG && edge != CREAM, "{edge:06x}");
        // symmetric
        assert_eq!(c.get(5, 10), c.get(14, 10));
        assert_eq!(c.get(10, 5), c.get(10, 14));
    }

    #[test]
    fn logo_colours() {
        let mut c = Canvas::new(64, 64);
        c.logo(0.0, 0.0, 64.0);
        assert_eq!(c.get(0, 0), BG);
        assert_eq!(c.get(32, 45), DOOR); // the doorway
        assert_eq!(c.get(22, 45), CREAM); // the frame
        let top = c.get(32, 6);
        let bottom = c.get(32, 57);
        assert!(top >> 16 > bottom >> 16 || (top >> 8 & 0xFF) > (bottom >> 8 & 0xFF));
    }

    #[test]
    fn mask_resize() {
        let mut m = Mask::new(4, 4);
        m.data.fill(255);
        let half = m.resize(2, 2);
        assert_eq!(half.data, vec![255; 4]);
        let mut m = Mask::new(2, 1);
        m.data = vec![255, 0];
        assert_eq!(m.resize(1, 1).data, vec![128]);
        let big = m.resize(4, 2);
        assert_eq!(big.data[0], 255);
        assert_eq!(big.data[3], 0);
    }
}
