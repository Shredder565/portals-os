//! The Linux framebuffer (/dev/fb0: simpledrm, efifb, virtio, vboxvideo and
//! every DRM driver's fbdev emulation): what format it has, mapping it, and
//! copying parts of the in-memory picture to it.
//!
//! For tests a plain file can stand in for it:
//!     PORTALS_SPLASH_FB=/tmp/fb PORTALS_SPLASH_FBINFO=1024x768x32
use crate::draw::{Canvas, Rect, Rgb};
use crate::sys;
use std::fs::{File, OpenOptions};
use std::io;
use std::os::raw::{c_ulong, c_void};
use std::os::unix::fs::MetadataExt;
use std::os::unix::io::AsRawFd;

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct Bitfield {
    pub offset: u32,
    pub length: u32,
    pub msb_right: u32,
}

/// struct fb_var_screeninfo
#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct VarInfo {
    pub xres: u32,
    pub yres: u32,
    pub xres_virtual: u32,
    pub yres_virtual: u32,
    pub xoffset: u32,
    pub yoffset: u32,
    pub bits_per_pixel: u32,
    pub grayscale: u32,
    pub red: Bitfield,
    pub green: Bitfield,
    pub blue: Bitfield,
    pub transp: Bitfield,
    pub nonstd: u32,
    pub activate: u32,
    pub height: u32,
    pub width: u32,
    pub accel_flags: u32,
    pub pixclock: u32,
    pub left_margin: u32,
    pub right_margin: u32,
    pub upper_margin: u32,
    pub lower_margin: u32,
    pub hsync_len: u32,
    pub vsync_len: u32,
    pub sync: u32,
    pub vmode: u32,
    pub rotate: u32,
    pub colorspace: u32,
    pub reserved: [u32; 4],
}

/// struct fb_fix_screeninfo
#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct FixInfo {
    pub id: [u8; 16],
    pub smem_start: c_ulong,
    pub smem_len: u32,
    pub type_: u32,
    pub type_aux: u32,
    pub visual: u32,
    pub xpanstep: u16,
    pub ypanstep: u16,
    pub ywrapstep: u16,
    pub line_length: u32,
    pub mmio_start: c_ulong,
    pub mmio_len: u32,
    pub accel: u32,
    pub capabilities: u16,
    pub reserved: [u16; 2],
}

const FB_TYPE_PACKED_PIXELS: u32 = 0;
const FB_VISUAL_TRUECOLOR: u32 = 2;
const FB_VISUAL_DIRECTCOLOR: u32 = 4;

/// How a pixel is stored: bytes per pixel and where red, green and blue are.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Format {
    pub bytes: u32,
    pub red: (u32, u32), // (offset, length) in bits
    pub green: (u32, u32),
    pub blue: (u32, u32),
}

// 4x4 ordered dither, for formats with fewer than 8 bits a channel.
const BAYER: [[u8; 4]; 4] = [[0, 8, 2, 10], [12, 4, 14, 6], [3, 11, 1, 9], [15, 7, 13, 5]];

impl Format {
    pub const XRGB8888: Format = Format { bytes: 4, red: (16, 8), green: (8, 8), blue: (0, 8) };
    pub const RGB888: Format = Format { bytes: 3, red: (16, 8), green: (8, 8), blue: (0, 8) };
    pub const RGB565: Format = Format { bytes: 2, red: (11, 5), green: (5, 6), blue: (0, 5) };

    pub fn from_var(v: &VarInfo) -> Option<Format> {
        let bytes = match v.bits_per_pixel {
            16 | 24 | 32 => v.bits_per_pixel / 8,
            _ => return None,
        };
        let f = Format {
            bytes,
            red: (v.red.offset, v.red.length),
            green: (v.green.offset, v.green.length),
            blue: (v.blue.offset, v.blue.length),
        };
        let ok = |(o, l): (u32, u32)| (1..=8).contains(&l) && o + l <= v.bits_per_pixel;
        if ok(f.red) && ok(f.green) && ok(f.blue) && v.red.msb_right == 0 {
            Some(f)
        } else {
            None
        }
    }

    pub fn is_xrgb8888(&self) -> bool {
        self.bytes == 4 && self.red == (16, 8) && self.green == (8, 8) && self.blue == (0, 8)
    }

    /// One pixel in this format; x and y pick the dither threshold.
    pub fn pack(&self, c: Rgb, x: i32, y: i32) -> u32 {
        let t = BAYER[(y & 3) as usize][(x & 3) as usize] as u32;
        let ch = |v: u32, (off, len): (u32, u32)| {
            let v = if len < 8 {
                // add up to one step of the target depth, then cut
                let step = 1u32 << (8 - len);
                (v + (t * step) / 16).min(255)
            } else {
                v
            };
            (v >> (8 - len)) << off
        };
        ch((c >> 16) & 0xFF, self.red) | ch((c >> 8) & 0xFF, self.green) | ch(c & 0xFF, self.blue)
    }

    /// Row y of `r` from the canvas, converted, into `out`.
    pub fn convert_row(&self, c: &Canvas, r: Rect, y: i32, out: &mut Vec<u8>) {
        out.clear();
        let row = &c.px[(y * c.width + r.x) as usize..(y * c.width + r.x + r.w) as usize];
        if self.is_xrgb8888() {
            for &p in row {
                out.extend_from_slice(&p.to_le_bytes());
            }
            return;
        }
        for (i, &p) in row.iter().enumerate() {
            let v = self.pack(p, r.x + i as i32, y);
            out.extend_from_slice(&v.to_le_bytes()[..self.bytes as usize]);
        }
    }
}

/// "1024x768x32" (bits 16, 24 or 32) for the stand-in framebuffer.
pub fn parse_info(s: &str) -> Option<(u32, u32, Format)> {
    let mut it = s.trim().split('x');
    let w: u32 = it.next()?.parse().ok()?;
    let h: u32 = it.next()?.parse().ok()?;
    let f = match it.next().unwrap_or("32") {
        "32" => Format::XRGB8888,
        "24" => Format::RGB888,
        "16" => Format::RGB565,
        _ => return None,
    };
    if it.next().is_some() || w == 0 || h == 0 || w > 16384 || h > 16384 {
        return None;
    }
    Some((w, h, f))
}

pub struct Framebuffer {
    file: File,
    path: String,
    ino: u64,
    map: *mut u8,
    len: usize,
    pub width: i32,
    pub height: i32,
    stride: usize,
    start: usize, // byte offset of the visible screen
    pub format: Format,
    fake: bool,
    row: Vec<u8>,
}

impl Framebuffer {
    /// The real device.
    pub fn open(path: &str) -> io::Result<Framebuffer> {
        let file = OpenOptions::new().read(true).write(true).open(path)?;
        let fd = file.as_raw_fd();
        let mut var = VarInfo::default();
        let mut fix = FixInfo::default();
        unsafe {
            if sys::ioctl(fd, sys::FBIOGET_VSCREENINFO, &mut var as *mut VarInfo) != 0
                || sys::ioctl(fd, sys::FBIOGET_FSCREENINFO, &mut fix as *mut FixInfo) != 0
            {
                return Err(io::Error::last_os_error());
            }
        }
        if fix.type_ != FB_TYPE_PACKED_PIXELS
            || (fix.visual != FB_VISUAL_TRUECOLOR && fix.visual != FB_VISUAL_DIRECTCOLOR)
        {
            return Err(io::Error::new(io::ErrorKind::Unsupported, "not a true-colour framebuffer"));
        }
        let format = Format::from_var(&var)
            .ok_or_else(|| io::Error::new(io::ErrorKind::Unsupported, "pixel format"))?;
        let stride = fix.line_length as usize;
        let start = var.yoffset as usize * stride + (var.xoffset * format.bytes) as usize;
        let mut len = fix.smem_len as usize;
        if len == 0 {
            len = stride * var.yres_virtual.max(var.yres) as usize;
        }
        let mut height = var.yres as usize;
        if start + stride * height > len {
            height = len.saturating_sub(start) / stride.max(1);
        }
        let width = (var.xres as usize).min(stride / format.bytes as usize);
        let ino = std::fs::metadata(path).map(|m| m.ino()).unwrap_or(0);
        Self::map(file, path, ino, len, width as i32, height as i32, stride, start, format, false)
    }

    /// A plain file standing in for the device (tests).
    pub fn open_fake(path: &str, info: &str) -> io::Result<Framebuffer> {
        let (w, h, format) = parse_info(info)
            .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidInput, "bad PORTALS_SPLASH_FBINFO"))?;
        let stride = (w * format.bytes) as usize;
        let len = stride * h as usize;
        let file = OpenOptions::new().read(true).write(true).create(true).truncate(false).open(path)?;
        if file.metadata()?.len() != len as u64 {
            file.set_len(len as u64)?;
        }
        let ino = file.metadata()?.ino();
        Self::map(file, path, ino, len, w as i32, h as i32, stride, 0, format, true)
    }

    #[allow(clippy::too_many_arguments)]
    fn map(
        file: File,
        path: &str,
        ino: u64,
        len: usize,
        width: i32,
        height: i32,
        stride: usize,
        start: usize,
        format: Format,
        fake: bool,
    ) -> io::Result<Framebuffer> {
        if width <= 0 || height <= 0 || len == 0 {
            return Err(io::Error::new(io::ErrorKind::InvalidData, "empty framebuffer"));
        }
        let p = unsafe {
            sys::mmap(
                std::ptr::null_mut(),
                len,
                sys::PROT_READ | sys::PROT_WRITE,
                sys::MAP_SHARED,
                file.as_raw_fd(),
                0,
            )
        };
        if p == sys::MAP_FAILED {
            return Err(io::Error::last_os_error());
        }
        Ok(Framebuffer {
            file,
            path: path.to_string(),
            ino,
            map: p as *mut u8,
            len,
            width,
            height,
            stride,
            start,
            format,
            fake,
            row: Vec::new(),
        })
    }

    /// Copy rectangle `r` of the canvas (same size as the screen) to the screen.
    pub fn present(&mut self, c: &Canvas, r: Rect) {
        let r = r.clip(self.width.min(c.width), self.height.min(c.height));
        if r.is_empty() {
            return;
        }
        let mut row = std::mem::take(&mut self.row);
        for y in r.y..r.y + r.h {
            self.format.convert_row(c, r, y, &mut row);
            let at = self.start + y as usize * self.stride + (r.x as u32 * self.format.bytes) as usize;
            if at + row.len() <= self.len {
                unsafe { std::ptr::copy_nonoverlapping(row.as_ptr(), self.map.add(at), row.len()) };
            }
        }
        self.row = row;
    }

    /// Is this still the screen? False once the driver went away or was
    /// replaced (simpledrm hands over to amdgpu/i915/nouveau... and /dev/fb0
    /// is made again), or the mode changed.
    pub fn still_valid(&self) -> bool {
        match std::fs::metadata(&self.path) {
            Ok(m) if m.ino() == self.ino => {}
            _ => return false,
        }
        if self.fake {
            return true;
        }
        let mut var = VarInfo::default();
        let ok = unsafe {
            sys::ioctl(self.file.as_raw_fd(), sys::FBIOGET_VSCREENINFO, &mut var as *mut VarInfo)
        } == 0;
        ok && var.xres as i32 >= self.width && var.yres as i32 >= self.height
            && Format::from_var(&var) == Some(self.format)
    }
}

impl Drop for Framebuffer {
    fn drop(&mut self) {
        unsafe {
            sys::munmap(self.map as *mut c_void, self.len);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn kernel_struct_sizes() {
        assert_eq!(std::mem::size_of::<VarInfo>(), 160);
        assert_eq!(std::mem::size_of::<FixInfo>(), 80);
    }

    fn var(bpp: u32, r: (u32, u32), g: (u32, u32), b: (u32, u32)) -> VarInfo {
        VarInfo {
            bits_per_pixel: bpp,
            red: Bitfield { offset: r.0, length: r.1, msb_right: 0 },
            green: Bitfield { offset: g.0, length: g.1, msb_right: 0 },
            blue: Bitfield { offset: b.0, length: b.1, msb_right: 0 },
            ..Default::default()
        }
    }

    #[test]
    fn formats_from_the_kernel() {
        assert_eq!(Format::from_var(&var(32, (16, 8), (8, 8), (0, 8))), Some(Format::XRGB8888));
        assert_eq!(Format::from_var(&var(16, (11, 5), (5, 6), (0, 5))), Some(Format::RGB565));
        let bgr = Format::from_var(&var(32, (0, 8), (8, 8), (16, 8))).unwrap();
        assert!(!bgr.is_xrgb8888());
        assert_eq!(Format::from_var(&var(8, (0, 8), (0, 8), (0, 8))), None);
        assert_eq!(Format::from_var(&var(16, (12, 5), (5, 6), (0, 5))), None);
    }

    #[test]
    fn packing() {
        let c = 0x12_34_56;
        assert_eq!(Format::XRGB8888.pack(c, 0, 0), 0x123456);
        let bgr = Format { bytes: 4, red: (0, 8), green: (8, 8), blue: (16, 8) };
        assert_eq!(bgr.pack(c, 0, 0), 0x563412);
        // 565 without dither at (0,0): threshold 0
        assert_eq!(Format::RGB565.pack(0xFFFFFF, 0, 0), 0xFFFF);
        assert_eq!(Format::RGB565.pack(0x000000, 3, 3), 0x0000);
        assert_eq!(Format::RGB565.pack(0xFF0000, 0, 0), 0xF800);
        assert_eq!(Format::RGB565.pack(0x00FF00, 0, 0), 0x07E0);
        assert_eq!(Format::RGB565.pack(0x0000FF, 0, 0), 0x001F);
        // full white stays white with any threshold
        for y in 0..4 {
            for x in 0..4 {
                assert_eq!(Format::RGB565.pack(0xFFFFFF, x, y), 0xFFFF);
            }
        }
        // dithering: a level between two 5-bit steps becomes a mix of both
        let lv = 0x0C; // 12: between 8 (1) and 16 (2) in 5 bits
        let mut ones = 0;
        let mut twos = 0;
        for y in 0..4 {
            for x in 0..4 {
                match Format::RGB565.pack(lv, x, y) {
                    1 => ones += 1,
                    2 => twos += 1,
                    v => panic!("{v}"),
                }
            }
        }
        assert_eq!((ones, twos), (8, 8));
    }

    #[test]
    fn row_conversion() {
        let mut c = Canvas::new(3, 1);
        c.px = vec![0xFF0000, 0x00FF00, 0x0000FF];
        let mut out = Vec::new();
        Format::XRGB8888.convert_row(&c, Rect::new(0, 0, 3, 1), 0, &mut out);
        assert_eq!(out, [0, 0, 0xFF, 0, 0, 0xFF, 0, 0, 0xFF, 0, 0, 0]);
        Format::RGB888.convert_row(&c, Rect::new(1, 0, 2, 1), 0, &mut out);
        assert_eq!(out, [0, 0xFF, 0, 0xFF, 0, 0]);
        Format::RGB565.convert_row(&c, Rect::new(0, 0, 1, 1), 0, &mut out);
        assert_eq!(out, [0x00, 0xF8]);
    }

    #[test]
    fn fake_info() {
        assert_eq!(parse_info("1024x768x32"), Some((1024, 768, Format::XRGB8888)));
        assert_eq!(parse_info("800x600x16"), Some((800, 600, Format::RGB565)));
        assert_eq!(parse_info("800x600"), Some((800, 600, Format::XRGB8888)));
        assert_eq!(parse_info("800x600x8"), None);
        assert_eq!(parse_info("0x600"), None);
        assert_eq!(parse_info("axb"), None);
    }

    #[test]
    fn fake_framebuffer_gets_pixels() {
        let path = std::env::temp_dir().join(format!("portals-splash-fb-test-{}", std::process::id()));
        let p = path.to_str().unwrap();
        {
            let mut fb = Framebuffer::open_fake(p, "4x2x16").unwrap();
            let mut c = Canvas::new(4, 2);
            c.px.fill(0xFFFFFF);
            fb.present(&c, Rect::new(1, 1, 2, 1));
            assert!(fb.still_valid());
        }
        let d = std::fs::read(p).unwrap();
        assert_eq!(d.len(), 16);
        assert_eq!(&d[8..], &[0, 0, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0]);
        std::fs::remove_file(p).unwrap();
    }
}
