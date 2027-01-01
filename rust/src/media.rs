//! Finds uncompressed pictures and sound, so that the right predictor is used.
//! Wrong guesses only cost compression, never correctness.

use crate::common::*;
use crate::rls::*;
use crate::sampled::*;

/// Parameters of machine code among the general segments: this and above. Only in hints and
/// for context mixing.
pub(crate) const PAR_CODE: u32 = 65536;
/// + 1: 64-bit.
pub(crate) const PAR_X86: u32 = PAR_CODE;
/// + position of the first instruction modulo 4.
pub(crate) const PAR_ARM64: u32 = PAR_CODE | 4;
pub(crate) fn code_par_ok(par: u32) -> bool {
    matches!(par - PAR_CODE, 0 | 1 | 4..8)
}

/// A region known to be uncompressed pixels or audio (found by the parsers), or machine code.
#[derive(Clone, Copy, Debug, PartialEq)]
pub(crate) struct Hint {
    pub(crate) a: usize,
    pub(crate) end: usize,
    pub(crate) par: u32,
    pub(crate) kind: u8,
}
#[derive(Default)]
pub(crate) struct Hints {
    pub(crate) h: Vec<Hint>,
}
/// `del` bytes at `at` were replaced by `ins` bytes.
pub(crate) struct Edit {
    pub(crate) at: usize,
    pub(crate) del: usize,
    pub(crate) ins: usize,
}

impl Hints {
    pub(crate) fn add(&mut self, a: usize, end: usize, kind: u8, par: u32) {
        self.h.push(Hint { a, end, par, kind });
    }
    /// Regions of machine code: start, end, parameter.
    pub(crate) fn add_code(&mut self, list: Vec<(usize, usize, u32)>) {
        for (a, end, par) in list {
            self.add(a, end, SEG_GEN, par);
        }
        self.sort();
    }
    pub(crate) fn add_pixels(&mut self, a: usize, end: usize, row: usize, bpp: usize) {
        if !(32..=PIX_ROW_MAX).contains(&row) || end < a + 2 * row {
            return;
        }
        let class = match bpp {
            1 => 1,
            3 => 2,
            4 => 3,
            _ => 0,
        };
        self.add(a, end, if class != 0 { SEG_PIX8 } else { SEG_GEN }, pix_par(row, class));
    }
    /// Adjusts the positions after `ed` (sorted by position) was applied.
    pub(crate) fn remap(&mut self, ed: &[Edit]) {
        let (mut k, mut shift) = (0, 0i64);
        self.h.retain_mut(|x| {
            while k < ed.len() && ed[k].at + ed[k].del <= x.a {
                shift += ed[k].ins as i64 - ed[k].del as i64;
                k += 1;
            }
            let moved = |x: usize, shift: i64| (x as i64 + shift) as usize;
            if k < ed.len() && ed[k].at < x.end {
                if x.par < PAR_CODE {
                    return false; // touched: forget it
                }
                // but code stays code
                x.a = moved(if ed[k].at < x.a { ed[k].at + ed[k].ins } else { x.a }, shift);
                while k < ed.len() && ed[k].at + ed[k].del <= x.end {
                    shift += ed[k].ins as i64 - ed[k].del as i64;
                    k += 1;
                }
                x.end = moved(if k < ed.len() { x.end.min(ed[k].at) } else { x.end }, shift);
            } else {
                (x.a, x.end) = (moved(x.a, shift), moved(x.end, shift));
            }
            true
        });
    }
    /// Sorts, then drops overlaps.
    pub(crate) fn sort(&mut self) {
        self.h.sort_by_key(|x| x.a);
        let mut end = 0;
        let mut first = true;
        self.h.retain(|x| {
            let keep = first || x.a >= end;
            if keep {
                (first, end) = (false, x.end);
            }
            keep
        });
    }
    /// The hint that covers most of `[a, end)`, if there is one.
    pub(crate) fn at(&self, a: usize, end: usize) -> Option<&Hint> {
        let lo = self.h.partition_point(|x| x.end <= a);
        self.h[lo..].iter().take_while(|x| x.a < end).find(|x| (x.end.min(end) - x.a.max(a)) * 10 >= (end - a) * 8)
    }
}

// The parsers return the number of bytes that need no further search, or 0.

fn bmp(b: &[u8], i: usize, h: &mut Hints) -> usize {
    let n = b.len();
    if i + 54 > n || le32(b, i + 6) != 0 {
        return 0;
    }
    let (off, hs, w) = (le32(b, i + 10), le32(b, i + 14), le32(b, i + 18));
    let (bits, cmp) = (le16(b, i + 28), le32(b, i + 30));
    let mut ht = le32(b, i + 22);
    if ht >> 31 != 0 {
        ht = ht.wrapping_neg(); // top-down rows
    }
    if !(40..=124).contains(&hs) || le16(b, i + 26) != 1 || !matches!(bits, 8 | 24 | 32) || (cmp != 0 && cmp != 3) {
        return 0;
    }
    if w == 0 || w > 16384 || ht == 0 || ht > 65535 || off < hs {
        return 0;
    }
    let row = (w as usize * bits as usize).div_ceil(32) * 4;
    let size = row as u64 * ht as u64;
    if off as u64 + size > (n - i) as u64 {
        return 0;
    }
    let (off, size) = (off as usize, size as usize);
    h.add_pixels(i + off, i + off + size, row, bits as usize / 8);
    off + size
}

/// P5: grey, P6: RGB.
fn pnm(b: &[u8], i: usize, h: &mut Hints) -> usize {
    let n = b.len();
    let bpp = if b[i + 1] == b'6' { 3 } else { 1 };
    let (mut p, mut v, mut k) = (i + 2, [0usize; 3], 0);
    while k < 3 {
        while p < n && matches!(b[p], b' ' | b'\n' | b'\t' | b'\r') {
            p += 1;
        }
        if p < n && b[p] == b'#' {
            // comment
            while p < n && b[p] != b'\n' {
                p += 1;
                if p - i > 200 {
                    return 0;
                }
            }
            continue;
        }
        let start = p;
        while p < n && b[p].is_ascii_digit() && v[k] < 100000 {
            v[k] = v[k] * 10 + (b[p] - b'0') as usize;
            p += 1;
        }
        if p == start || p - i > 200 {
            return 0;
        }
        k += 1;
    }
    p += 1;
    if v[2] != 255 || v[0] == 0 || v[1] == 0 || p > n || v[0] as u64 * v[1] as u64 * bpp > (n - p) as u64 {
        return 0;
    }
    let bpp = bpp as usize;
    let size = v[0] * v[1] * bpp;
    h.add_pixels(p, p + size, v[0] * bpp, bpp);
    p - i + size
}

fn wav(b: &[u8], i: usize, h: &mut Hints) -> usize {
    let n = b.len();
    if i + 44 > n || !has(b, i + 8, b"WAVEfmt ") {
        return 0;
    }
    let (fl, tag, ch, bits) = (le32(b, i + 16), le16(b, i + 20), le16(b, i + 22), le16(b, i + 34));
    if !(16..=64).contains(&fl) || (tag != 1 && tag != 0xfffe) || !(1..=2).contains(&ch) || (bits != 16 && bits != 24) {
        return 0;
    }
    let mut p = i + 20 + fl as usize;
    for _ in 0..64 {
        if p + 8 > n {
            break;
        }
        let l = le32(b, p + 4) as usize;
        if has(b, p, b"data") {
            let a = p + 8;
            let end = if l > n - a { n } else { a + l }; // streams with an unknown length say 0xffffffff
            if end - a > 4096 {
                h.add(a, end, if ch == 2 { SEG_STEREO } else { SEG_MONO }, if bits == 24 { SIG_24 } else { 0 });
            }
            return end - i;
        }
        if l > n - p - 8 {
            return 0;
        }
        p += 8 + l + (l & 1);
    }
    0
}

/// `work`: strips we may still visit.
fn tiff(b: &[u8], i: usize, h: &mut Hints, work: &mut usize) -> usize {
    let t = &b[i..];
    let m = t.len() as u64;
    let be = t[0] == b'M';
    // callers check the positions
    let u16 = |o: u64| if be { be16(t, o as usize) } else { le16(t, o as usize) };
    let u32 = |o: u64| if be { be32(t, o as usize) } else { le32(t, o as usize) };
    let ifd = u32(4) as u64;
    if ifd < 8 || ifd + 2 > m {
        return 0;
    }
    let cnt = u16(ifd) as u64;
    if !(8..=200).contains(&cnt) || ifd + 2 + 12 * cnt > m {
        return 0;
    }
    let (mut w, mut ht, mut bits, mut comp, mut spp, mut planar) = (0, 0, 1, 1, 1, 1);
    let (mut so, mut ns, mut sc, mut sizes) = (0, 0u64, 0, (0u32, false)); // strip offsets, strip sizes
    for k in 0..cnt {
        let o = ifd + 2 + 12 * k;
        let (tag, kind, c) = (u16(o), u16(o + 2), u32(o + 4));
        let short = kind == 3;
        let v = if short { u16(o + 8) } else { u32(o + 8) };
        let at = if (if short { 2 } else { 4 }) * c as u64 <= 4 { o + 8 } else { u32(o + 8) as u64 };
        match tag {
            256 => w = v,
            257 => ht = v,
            258 if c > 2 => bits = if at + 2 <= m { u16(at) } else { 0 },
            258 => bits = u16(o + 8),
            259 => comp = v,
            273 if kind == 4 => (so, ns) = (at, c as u64),
            277 => spp = v,
            279 => (sc, sizes) = (at, (c, short)),
            284 => planar = v,
            _ => {}
        }
    }
    let (count, is16) = (sizes.0 & 0x7fff_ffff, sizes.1 || sizes.0 >> 31 != 0);
    if comp != 1 || planar != 1 || w == 0 || ht == 0 || w > 65535 || ht > 65535 {
        return 0;
    }
    if ns == 0 || count as u64 != ns || (bits != 8 && bits != 16) {
        return 0;
    }
    let width = if is16 { 2 } else { 4 };
    if so + 4 * ns > m || sc + width * ns > m {
        return 0;
    }
    if ns > *work as u64 {
        return 0;
    }
    *work -= ns as usize;
    let row = w as u64 * spp as u64 * (bits / 8) as u64;
    let a = u32(so) as u64;
    let mut end = a; // merge strips that follow each other
    for k in 0..ns {
        let o = u32(so + 4 * k) as u64;
        let l = if is16 { u16(sc + 2 * k) } else { u32(sc + 4 * k) } as u64;
        if o != end || l > m - o.min(m) {
            return 0;
        }
        end += l;
    }
    let (from, to) = (i + a as usize, i + end as usize);
    if bits == 8 {
        h.add_pixels(from, to, usize::try_from(row).unwrap_or(0), spp as usize);
    } else if spp == 1 && (32..=SIG_WMAX as u32).contains(&w) && end - a > 4096 {
        h.add(from, to, SEG_MONO, w | if be { SIG_BE } else { 0 } | sig_phase(from as u32 & 1));
    }
    if a < 8 { 0 } else { 4 }
}

/// BMP, PNM, TIFF, WAV.
pub(crate) fn media_scan(b: &[u8], h: &mut Hints) {
    let mut i = 0;
    let mut work = b.len() / 4 + 65536;
    while i + 64 < b.len() {
        let l = match b[i] {
            b'B' if b[i + 1] == b'M' => bmp(b, i, h),
            b'R' if has(b, i, b"RIFF") => wav(b, i, h),
            b'P' if matches!(b[i + 1], b'5' | b'6') && matches!(b[i + 2], b'\n' | b' ') => pnm(b, i, h),
            b'I' if has(b, i, b"II*\0") => tiff(b, i, h, &mut work),
            b'M' if has(b, i, b"MM\0*") => tiff(b, i, h, &mut work),
            _ => 0,
        };
        i += l.max(1);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn hints() {
        let mut h = Hints::default();
        h.add(500, 900, SEG_MONO, 0);
        h.add(100, 200, SEG_MONO, 1);
        h.add(150, 300, SEG_MONO, 2);
        h.add(300, 400, SEG_MONO, 3);
        h.sort();
        assert_eq!(h.h.iter().map(|x| x.a).collect::<Vec<_>>(), [100, 300, 500]);
        assert_eq!(h.at(500, 600).map(|x| x.a), Some(500));
        assert_eq!(h.at(850, 950), None);
        assert_eq!(h.at(395, 505), None);
        h.remap(&[Edit { at: 0, del: 50, ins: 10 }, Edit { at: 350, del: 10, ins: 10 }, Edit { at: 450, del: 0, ins: 7 }]);
        assert_eq!(h.h, [Hint { a: 60, end: 160, par: 1, kind: SEG_MONO }, Hint { a: 467, end: 867, par: 0, kind: SEG_MONO }]);
    }

    #[test]
    fn pictures() {
        let mut b = b"xP6 # comment\n 40\t3\n255\n".to_vec();
        let at = b.len();
        b.resize(at + 360 + 80, 7);
        let mut h = Hints::default();
        media_scan(&b, &mut h);
        assert_eq!(h.h, [Hint { a: at, end: at + 360, par: pix_par(120, 2), kind: SEG_PIX8 }]);
    }
}
