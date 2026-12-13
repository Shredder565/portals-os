//! A small PNG writer for `--render-to` (no crates): 8-bit RGB, the "Sub"
//! filter on every row and one fixed-Huffman deflate block that only knows
//! literals and byte runs (distance 1). The flat background turns into long
//! runs of zeros, so a 1920x1080 splash is a few tens of KB.

const CRC_POLY: u32 = 0xEDB8_8320;

pub fn crc32(data: &[u8]) -> u32 {
    let mut table = [0u32; 256];
    for (n, t) in table.iter_mut().enumerate() {
        let mut c = n as u32;
        for _ in 0..8 {
            c = if c & 1 != 0 { CRC_POLY ^ (c >> 1) } else { c >> 1 };
        }
        *t = c;
    }
    let mut c = !0u32;
    for &b in data {
        c = table[((c ^ b as u32) & 0xFF) as usize] ^ (c >> 8);
    }
    !c
}

pub fn adler32(data: &[u8]) -> u32 {
    let (mut a, mut b) = (1u32, 0u32);
    for chunk in data.chunks(5552) {
        for &x in chunk {
            a += x as u32;
            b += a;
        }
        a %= 65521;
        b %= 65521;
    }
    (b << 16) | a
}

struct Bits {
    out: Vec<u8>,
    acc: u64,
    n: u32,
}

impl Bits {
    fn put(&mut self, v: u32, n: u32) {
        self.acc |= (v as u64) << self.n;
        self.n += n;
        while self.n >= 8 {
            self.out.push(self.acc as u8);
            self.acc >>= 8;
            self.n -= 8;
        }
    }
    /// A Huffman code: most significant bit first.
    fn code(&mut self, code: u32, len: u32) {
        let mut r = 0;
        for i in 0..len {
            r |= ((code >> i) & 1) << (len - 1 - i);
        }
        self.put(r, len);
    }
    fn finish(mut self) -> Vec<u8> {
        if self.n > 0 {
            self.out.push(self.acc as u8);
        }
        self.out
    }
}

/// Fixed literal/length code (RFC 1951 3.2.6).
fn lit(b: &mut Bits, v: u32) {
    match v {
        0..=143 => b.code(0x30 + v, 8),
        144..=255 => b.code(0x190 + v - 144, 9),
        256..=279 => b.code(v - 256, 7),
        _ => b.code(0xC0 + v - 280, 8),
    }
}

const LEN_BASE: [u32; 29] = [
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131,
    163, 195, 227, 258,
];
const LEN_EXTRA: [u32; 29] =
    [0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0];

fn run(b: &mut Bits, len: u32) {
    let i = LEN_BASE.iter().rposition(|&base| base <= len).unwrap();
    lit(b, 257 + i as u32);
    b.put(len - LEN_BASE[i], LEN_EXTRA[i]);
    b.code(0, 5); // distance code 0: distance 1
}

/// zlib stream of `data`.
pub fn zlib(data: &[u8]) -> Vec<u8> {
    let mut b = Bits { out: vec![0x78, 0x01], acc: 0, n: 0 };
    b.put(1, 1); // last block
    b.put(1, 2); // fixed Huffman
    let mut i = 0;
    while i < data.len() {
        let v = data[i];
        lit(&mut b, v as u32);
        i += 1;
        let mut n = 0;
        while i + n < data.len() && data[i + n] == v && n < 258 {
            n += 1;
        }
        if n >= 3 {
            run(&mut b, n as u32);
            i += n;
        }
    }
    lit(&mut b, 256);
    let mut out = b.finish();
    out.extend_from_slice(&adler32(data).to_be_bytes());
    out
}

fn chunk(out: &mut Vec<u8>, kind: &[u8; 4], data: &[u8]) {
    out.extend_from_slice(&(data.len() as u32).to_be_bytes());
    let start = out.len();
    out.extend_from_slice(kind);
    out.extend_from_slice(data);
    let crc = crc32(&out[start..]);
    out.extend_from_slice(&crc.to_be_bytes());
}

/// PNG of a width x height picture of 0x00RRGGBB pixels.
pub fn encode(width: u32, height: u32, px: &[u32]) -> Vec<u8> {
    let mut raw = Vec::with_capacity((width as usize * 3 + 1) * height as usize);
    for y in 0..height as usize {
        raw.push(1); // Sub
        let row = &px[y * width as usize..(y + 1) * width as usize];
        let mut prev = [0u8; 3];
        for &p in row {
            let c = [(p >> 16) as u8, (p >> 8) as u8, p as u8];
            for k in 0..3 {
                raw.push(c[k].wrapping_sub(prev[k]));
            }
            prev = c;
        }
    }
    let mut out = b"\x89PNG\r\n\x1a\n".to_vec();
    let mut ihdr = Vec::new();
    ihdr.extend_from_slice(&width.to_be_bytes());
    ihdr.extend_from_slice(&height.to_be_bytes());
    ihdr.extend_from_slice(&[8, 2, 0, 0, 0]); // 8 bit, RGB
    chunk(&mut out, b"IHDR", &ihdr);
    chunk(&mut out, b"IDAT", &zlib(&raw));
    chunk(&mut out, b"IEND", &[]);
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Just enough inflate for what `zlib` writes (one fixed-Huffman block).
    fn inflate(z: &[u8]) -> Vec<u8> {
        assert_eq!(&z[..2], &[0x78, 0x01]);
        let d = &z[2..z.len() - 4];
        let mut pos = 0usize;
        let mut bit = |n: u32| {
            let mut v = 0;
            for i in 0..n {
                let b = (d[pos / 8] >> (pos % 8)) & 1;
                v |= (b as u32) << i;
                pos += 1;
            }
            v
        };
        assert_eq!(bit(1), 1);
        assert_eq!(bit(2), 1);
        let mut out: Vec<u8> = Vec::new();
        loop {
            let mut code = 0;
            for _ in 0..7 {
                code = (code << 1) | bit(1);
            }
            let sym = if code <= 0x17 {
                code + 256
            } else {
                code = (code << 1) | bit(1);
                if (0x30..=0xBF).contains(&code) {
                    code - 0x30
                } else if (0xC0..=0xC7).contains(&code) {
                    code - 0xC0 + 280
                } else {
                    code = (code << 1) | bit(1);
                    code - 0x190 + 144
                }
            };
            match sym {
                0..=255 => out.push(sym as u8),
                256 => break,
                _ => {
                    let i = (sym - 257) as usize;
                    let len = LEN_BASE[i] + bit(LEN_EXTRA[i]);
                    let mut dc = 0;
                    for _ in 0..5 {
                        dc = (dc << 1) | bit(1);
                    }
                    assert_eq!(dc, 0);
                    for _ in 0..len {
                        out.push(*out.last().unwrap());
                    }
                }
            }
        }
        assert_eq!(u32::from_be_bytes(z[z.len() - 4..].try_into().unwrap()), adler32(&out));
        out
    }

    #[test]
    fn checksums() {
        assert_eq!(crc32(b"123456789"), 0xCBF4_3926);
        assert_eq!(crc32(b"IEND"), 0xAE42_6082);
        assert_eq!(adler32(b"Wikipedia"), 0x11E6_0398);
        assert_eq!(adler32(b""), 1);
    }

    #[test]
    fn deflate_round_trip() {
        let mut data = vec![0u8; 1000];
        data.extend((0..=255u8).cycle().take(700));
        data.extend([7u8; 5]);
        data.extend([9u8; 3]);
        data.extend([1, 2, 3]);
        for d in [&data[..], &[][..], &[42][..], &[5, 5, 5, 5][..]] {
            assert_eq!(inflate(&zlib(d)), d);
        }
        assert!(zlib(&[0u8; 100_000]).len() < 2000);
    }

    #[test]
    fn png_structure() {
        let png = encode(2, 2, &[0xFF0000, 0x00FF00, 0x0000FF, 0xFFFFFF]);
        assert_eq!(&png[..8], b"\x89PNG\r\n\x1a\n");
        assert_eq!(&png[12..16], b"IHDR");
        assert_eq!(&png[16..24], &[0, 0, 0, 2, 0, 0, 0, 2]);
        assert!(png.ends_with(&[0, 0, 0, 0, b'I', b'E', b'N', b'D', 0xAE, 0x42, 0x60, 0x82]));
        let idat_len = u32::from_be_bytes(png[33..37].try_into().unwrap()) as usize;
        assert_eq!(&png[37..41], b"IDAT");
        let raw = inflate(&png[41..41 + idat_len]);
        assert_eq!(raw, [1, 255, 0, 0, 1, 255, 0, 1, 0, 0, 255, 255, 255, 0]);
    }
}
