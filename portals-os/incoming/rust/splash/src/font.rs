//! Text: glyphs pre-drawn at 48 px from Noto Sans / Open Sans by
//! tools/make-font.py (src/font.bin, 4-bit coverage), set into one line at
//! that size and then scaled to the size the screen needs.
use crate::draw::Mask;

static FONT: &[u8] = include_bytes!("font.bin");

#[derive(Clone, Copy, Debug)]
pub struct Glyph {
    pub cp: u32,
    pub left: i32,
    pub top: i32,
    pub width: i32,
    pub height: i32,
    pub advance: i32, // 1/64 px
    pub offset: usize,
}

pub struct Font {
    pub em: i32,
    pub ascent: i32,
    pub descent: i32,
    glyphs: Vec<Glyph>,
    kerns: Vec<(u32, u32, i32)>,
    bits: &'static [u8],
}

fn u16_at(d: &[u8], i: usize) -> u32 {
    u16::from_le_bytes([d[i], d[i + 1]]) as u32
}
fn i16_at(d: &[u8], i: usize) -> i32 {
    i16::from_le_bytes([d[i], d[i + 1]]) as i32
}
fn u32_at(d: &[u8], i: usize) -> u32 {
    u32::from_le_bytes([d[i], d[i + 1], d[i + 2], d[i + 3]])
}

impl Font {
    pub fn embedded() -> Font {
        Font::parse(FONT).expect("font.bin is broken")
    }

    pub fn parse(d: &'static [u8]) -> Option<Font> {
        if d.len() < 16 || &d[..4] != b"PSF\x01" {
            return None;
        }
        let em = u16_at(d, 4) as i32;
        let ascent = u16_at(d, 6) as i32;
        let descent = u16_at(d, 8) as i32;
        let count = u16_at(d, 10) as usize;
        let nkern = u32_at(d, 12) as usize;
        let mut i = 16;
        let mut glyphs = Vec::with_capacity(count);
        for _ in 0..count {
            if i + 18 > d.len() {
                return None;
            }
            glyphs.push(Glyph {
                cp: u32_at(d, i),
                left: i16_at(d, i + 4),
                top: i16_at(d, i + 6),
                width: u16_at(d, i + 8) as i32,
                height: u16_at(d, i + 10) as i32,
                advance: u16_at(d, i + 12) as i32,
                offset: u32_at(d, i + 14) as usize,
            });
            i += 18;
        }
        let mut kerns = Vec::with_capacity(nkern);
        for _ in 0..nkern {
            if i + 10 > d.len() {
                return None;
            }
            kerns.push((u32_at(d, i), u32_at(d, i + 4), i16_at(d, i + 8)));
            i += 10;
        }
        glyphs.sort_by_key(|g| g.cp);
        kerns.sort();
        let bits = &d[i..];
        for g in &glyphs {
            if g.offset + ((g.width + 1) / 2 * g.height) as usize > bits.len() {
                return None;
            }
        }
        Some(Font { em, ascent, descent, glyphs, kerns, bits })
    }

    pub fn glyph(&self, c: char) -> &Glyph {
        let find = |cp: u32| self.glyphs.binary_search_by_key(&cp, |g| g.cp).ok();
        let i = find(c as u32)
            .or_else(|| find(fallback(c) as u32))
            .or_else(|| find('?' as u32))
            .unwrap_or(0);
        &self.glyphs[i]
    }

    fn kern(&self, a: char, b: char) -> i32 {
        self.kerns
            .binary_search_by(|k| (k.0, k.1).cmp(&(a as u32, b as u32)))
            .map(|i| self.kerns[i].2)
            .unwrap_or(0)
    }

    /// Pen positions (1/64 px at em size) of each character, and the total width.
    fn layout(&self, text: &str) -> (Vec<(char, i32)>, i32) {
        let mut pen = 0;
        let mut out = Vec::new();
        let mut prev: Option<char> = None;
        for c in text.chars() {
            if let Some(p) = prev {
                pen += self.kern(p, c);
            }
            out.push((c, pen));
            pen += self.glyph(c).advance;
            prev = Some(c);
        }
        (out, pen)
    }

    /// Width of the text in pixels at `px` size.
    #[cfg(test)]
    pub fn measure(&self, text: &str, px: f64) -> f64 {
        self.layout(text).1 as f64 / 64.0 * px / self.em as f64
    }

    /// One line of text as a coverage mask, `px` pixels per em. The mask is
    /// line-high: (ascent + descent) scaled; the baseline is at ascent.
    pub fn render(&self, text: &str, px: f64) -> Mask {
        let (pens, total) = self.layout(text);
        let pad = 2;
        let w = (total + 63) / 64 + pad * 2;
        let h = self.ascent + self.descent;
        let mut m = Mask::new(w.max(1), h);
        for (c, pen) in pens {
            let g = self.glyph(c);
            let x0 = (pen + 32) / 64 + g.left + pad;
            let y0 = self.ascent - g.top;
            let stride = ((g.width + 1) / 2) as usize;
            for gy in 0..g.height {
                for gx in 0..g.width {
                    let byte = self.bits[g.offset + gy as usize * stride + gx as usize / 2];
                    let nib = if gx % 2 == 0 { byte >> 4 } else { byte & 15 };
                    if nib == 0 {
                        continue;
                    }
                    let (x, y) = (x0 + gx, y0 + gy);
                    if x >= 0 && y >= 0 && x < m.width && y < m.height {
                        let i = (y * m.width + x) as usize;
                        m.data[i] = m.data[i].saturating_add(nib * 17);
                    }
                }
            }
        }
        let s = px / self.em as f64;
        if (s - 1.0).abs() < 1e-6 {
            return m;
        }
        let nw = ((w as f64 * s).round() as i32).max(1);
        let nh = ((h as f64 * s).round() as i32).max(1);
        m.resize(nw, nh)
    }
}

/// Characters the font does not have, drawn as a near one.
fn fallback(c: char) -> char {
    match c {
        '\u{2032}' => '\'',
        '\u{2033}' => '"',
        '\u{2010}' | '\u{2011}' | '\u{2012}' | '\u{2212}' => '-',
        '\u{201A}' => ',',
        '\u{00A0}' | '\u{2002}'..='\u{200A}' => ' ',
        _ => '?',
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn embedded_font_loads() {
        let f = Font::embedded();
        assert_eq!(f.em, 48);
        assert!(f.ascent > 30 && f.descent > 5);
        assert_eq!(f.glyph('A').cp, 'A' as u32);
        assert_eq!(f.glyph('\u{2019}').cp, 0x2019);
        assert_eq!(f.glyph('\u{4E00}').cp, '?' as u32);
        assert_eq!(f.glyph(' ').width, 0);
        assert!(f.glyph(' ').advance > 0);
    }

    #[test]
    fn measuring_scales() {
        let f = Font::embedded();
        let a = f.measure("Working on updates", 48.0);
        let b = f.measure("Working on updates", 24.0);
        assert!((a / 2.0 - b).abs() < 1e-9);
        assert!(f.measure("WWW", 24.0) > f.measure("iii", 24.0));
        assert_eq!(f.measure("", 24.0), 0.0);
    }

    #[test]
    fn rendering_has_ink_where_letters_are() {
        let f = Font::embedded();
        let m = f.render("Hi", 24.0);
        assert_eq!(m.height, ((f.ascent + f.descent) as f64 * 0.5).round() as i32);
        assert!(m.data.iter().any(|&a| a > 200));
        let blank = f.render("   ", 24.0);
        assert!(blank.data.iter().all(|&a| a == 0));
    }

    #[test]
    fn broken_font_is_rejected() {
        assert!(Font::parse(b"nope").is_none());
        assert!(Font::parse(&FONT[..40]).is_none());
    }
}
