//! Branch filter for ARM64 executables, and removal of long repeats.

use crate::common::*;
use crate::frame::{LAYER_COPIES, LAYER_DEDUP};
use crate::media::*;

// ---------- branch filter ----------
// Calls and jumps hold distances relative to their own position. Turned into
// absolute targets, calls of the same function look the same everywhere.

const X86: u64 = 1;
const ARM64: u64 = 2;
struct Code {
    a: usize,
    len: usize,
}

/// Only for archives made before 1.2; now `split` does this better. The encoder walked
/// backwards.
fn x86_inverse(p: &mut [u8]) {
    for i in 0..p.len().saturating_sub(4) {
        let q = &mut p[i..i + 5];
        if q[0] & 254 == 0xe8 && q[4].wrapping_add(1) & 254 == 0 {
            let v = q[1] as u32 | (q[2] as u32) << 8 | (q[3] as u32) << 16;
            let v = v.wrapping_sub(i as u32);
            q[1..4].copy_from_slice(&v.to_le_bytes()[..3]);
        }
    }
}
fn arm64(p: &mut [u8], inverse: bool) {
    for (i, q) in (0u32..).zip(p.chunks_exact_mut(4)) {
        let v = le32(q, 0);
        if v >> 26 != 0x25 {
            continue; // not BL
        }
        let t = if inverse { v.wrapping_sub(i) } else { v.wrapping_add(i) };
        q.copy_from_slice(&(0x25 << 26 | t & 0x3ff_ffff).to_le_bytes());
    }
}

/// Code sections of the ARM64 executable at `i`, at most 96. `i + 256 < b.len()`. They
/// may be cut off by the end of the data.
fn code_regions(b: &[u8], i: usize) -> Vec<Code> {
    let mut out = Vec::new();
    let p = &b[i..];
    let m = p.len() as u64;
    let mut add = |off: u32, len: u32| {
        if off as u64 <= m {
            out.push(Code { a: i + off as usize, len: (len as u64).min(m - off as u64) as usize });
        }
    };
    if has(p, 0, b"MZ") {
        // Windows: PE
        let pe = le32(p, 60) as usize;
        if !(64..=4096).contains(&pe) || pe + 24 > p.len() || !has(p, pe, b"PE\0\0") {
            return out;
        }
        let (mach, ns, opt) = (le16(p, pe + 4), le16(p, pe + 6) as usize, le16(p, pe + 20) as usize);
        if mach != 0xaa64 {
            return out;
        }
        for k in 0..ns.min(96) {
            let s = pe + 24 + opt + 40 * k;
            if s + 40 > p.len() {
                break;
            }
            if le32(p, s + 36) & 0x20 != 0 {
                add(le32(p, s + 20), le32(p, s + 16)); // IMAGE_SCN_CNT_CODE
            }
        }
    } else if has(p, 0, b"\x7fELF") && p[5] == 1 {
        // Linux and others: little-endian ELF
        let w64 = p[4] == 2;
        if le16(p, 18) != 183 {
            return out;
        }
        let ph = le32(p, if w64 { 32 } else { 28 }) as u64;
        let es = le16(p, if w64 { 54 } else { 42 }) as u64;
        let cnt = le16(p, if w64 { 56 } else { 44 }) as u64;
        for k in 0..cnt.min(64) {
            let s = ph + es * k;
            if es < 32 || s + 56 > m {
                break;
            }
            let s = s as usize;
            let flags = le32(p, s + if w64 { 4 } else { 24 });
            if le32(p, s) == 1 && flags & 1 != 0 {
                add(le32(p, s + if w64 { 8 } else { 4 }), le32(p, s + if w64 { 32 } else { 16 })); // PT_LOAD, executable
            }
        }
    } else if le32(p, 0) == 0xfeed_facf {
        // macOS: 64-bit Mach-O
        if le32(p, 4) != 0x0100_000c {
            return out;
        }
        let mut s = 32;
        for _ in 0..le32(p, 16).min(64) {
            if s + 72 > p.len() {
                break;
            }
            let l = le32(p, s + 4) as usize;
            if le32(p, s) == 0x19 && has(p, s + 8, b"__TEXT\0") {
                add(le32(p, s + 40), le32(p, s + 48));
            }
            if l < 8 || l > p.len() - s {
                break;
            }
            s += l;
        }
    }
    out
}

/// Filters `b` in place and returns the side information; `None`: nothing to do, `b` is
/// unchanged.
pub(crate) fn branch_forward(b: &mut std::borrow::Cow<[u8]>) -> Option<Vec<u8>> {
    let n = b.len();
    let (mut end, mut regions, mut i) = (0, 0, 0);
    let mut list = Vec::new();
    while i + 256 < n {
        let mut skip = 0;
        if matches!((b[i], b[i + 1]), (b'M', b'Z') | (0x7f, b'E') | (0xcf, 0xfa)) {
            let found = code_regions(b, i);
            skip = found.iter().map(|c| c.a + c.len - i).max().unwrap_or(0);
            for c in found {
                if c.a < end || c.len < 64 {
                    continue; // regions must be ordered and disjoint
                }
                arm64(&mut b.to_mut()[c.a..c.a + c.len], false); // never touches the caller's data
                put_varint(&mut list, (c.a - end) as u64);
                put_varint(&mut list, (c.len as u64) << 2 | ARM64);
                end = c.a + c.len;
                regions += 1;
            }
        }
        i += skip.max(1);
    }
    if regions == 0 {
        return None;
    }
    let mut side = Vec::new();
    put_varint(&mut side, regions);
    side.extend(list);
    Some(side)
}
pub(crate) fn branch_inverse(b: &mut [u8], side: &[u8]) -> Res<()> {
    let mut r = Rd::new(side);
    let mut end = 0;
    for _ in 0..r.varint()? {
        let (gap, v) = (r.varint()?, r.varint()?);
        let len = v >> 2;
        let left = (b.len() - end) as u64;
        if gap > left || len > left - gap {
            return Err(Fail::Corrupt);
        }
        let a = end + gap as usize;
        end = a + len as usize;
        match v & 3 {
            X86 => x86_inverse(&mut b[a..end]),
            ARM64 => arm64(&mut b[a..end], true),
            _ => return Err(Fail::Corrupt),
        }
    }
    if r.left() != 0 { Err(Fail::Corrupt) } else { Ok(()) }
}

// ---------- long repeats ----------
// Groups are coded in parallel and cannot see each other, so long copies of earlier data
// are taken out first. Copies the coder would find itself are better left to it, unless
// they are very long.

/// Smallest copy in the old layout.
const DEDUP_MIN: usize = 2048;
/// If the coder sees the source, too: it needs few bits for a copy.
const NEAR_MIN: usize = 8192;
/// If it probably does not, or in machine code and other binary data.
const SHORT_MIN: usize = 256;
/// One anchor per block of this size; matches are found at any offset.
const ANCHOR: usize = 32;
/// What is left must not lose its alignment.
const ALIGN: usize = 4;

/// Runs and simple patterns compress well anyway.
fn worth_anchoring(p: &[u8]) -> bool {
    let mut kinds = ByteSet::default();
    kinds.add(p);
    kinds.len() >= 8
}
fn is_text(p: &[u8]) -> bool {
    p.iter().filter(|x| matches!(x, 32..127 | 10 | 13 | 9)).count() >= ANCHOR - ANCHOR / 8
}
/// Counts different byte values.
#[derive(Default)]
pub(crate) struct ByteSet([u32; 8]);
impl ByteSet {
    pub(crate) fn add(&mut self, p: &[u8]) {
        for &x in p {
            self.0[(x >> 5) as usize] |= 1 << (x & 31);
        }
    }
    pub(crate) fn len(&self) -> u32 {
        self.0.iter().map(|x| x.count_ones()).sum()
    }
}

/// Copies in the new layout.
struct CopyModel {
    gap: NumModel,
    len: NumModel,
    dist: NumModel,
    same: Prob,
    last: u32,
}
impl CopyModel {
    fn new() -> CopyModel {
        CopyModel { gap: NumModel::INIT, len: NumModel::INIT, dist: NumModel::INIT, same: Prob::INIT, last: 0 }
    }
    /// Gap, length in units of `ALIGN` beyond `SHORT_MIN`, distance.
    fn code(&mut self, c: &mut Rc, v: [u32; 3]) -> [u32; 3] {
        let (gap, len) = (c.num(&mut self.gap, v[0]), c.num(&mut self.len, v[1]));
        if !c.prob(&mut self.same, v[2] == self.last) {
            self.last = c.num(&mut self.dist, v[2]);
        }
        [gap, len, self.last]
    }
}

/// `groups`: how many the coder will probably form. Returns the kind of layer, the shortened
/// data and the side information.
pub(crate) fn dedup_forward(b: &[u8], groups: usize, h: &mut Hints) -> Option<(u8, Vec<u8>, Vec<u8>)> {
    let n = b.len();
    if n < 2 * DEDUP_MIN {
        return None;
    }
    let mut bits = 10;
    while bits < 23 && (ANCHOR as u64) << bits < 2 * n as u64 {
        bits += 1;
    }
    let mut tab = vec![0u32; 1 << bits]; // block number + 1
    let zone = if groups > 1 { n / groups + 1 } else { n };
    const MUL: u32 = 0x2F0B_4C47;
    let top = MUL.wrapping_pow(ANCHOR as u32 - 1);
    let mut roll = 0u32;
    let mut copies: Vec<(usize, usize, usize)> = Vec::new(); // place, source, length
    let (mut done, mut pos) = (0, 0);
    let mut quiet = 0; // no lookups before this position
    let mut fresh = true;
    while pos + ANCHOR <= n {
        let here = &b[pos..pos + ANCHOR];
        if fresh {
            roll = here.iter().fold(0u32, |r, &x| r.wrapping_mul(MUL).wrapping_add(x as u32 + 1));
            fresh = false;
        }
        let slot = (roll.wrapping_mul(0x9E37_79B1) >> (32 - bits)) as usize;
        if tab[slot] != 0 && pos >= quiet {
            let (mut src, mut a) = ((tab[slot] as usize - 1) * ANCHOR, pos);
            let dist = pos - src; // source and copy must not overlap
            if dist >= DEDUP_MIN && b[src..src + ANCHOR] == *here {
                let mut l = match_len(b, src, pos, dist.min(n - pos));
                while l < dist && a > done && src > 0 && b[src - 1] == b[a - 1] {
                    a -= 1;
                    src -= 1;
                    l += 1;
                }
                l -= l % ALIGN;
                let min = if zone < n && (src / zone != a / zone || !is_text(here)) { SHORT_MIN } else { NEAR_MIN };
                // pictures and sound lose their geometry if parts disappear
                if l >= min && (l >= 4 * SEG || h.at(a, a + l.min(SEG)).is_none()) {
                    copies.push((a, src, l));
                    pos = a + l;
                    done = pos;
                    fresh = true;
                    continue;
                }
                quiet = a + l; // do not measure the same match again
            }
        }
        if pos % ANCHOR == 0 && worth_anchoring(here) {
            tab[slot] = (pos / ANCHOR) as u32 + 1;
        }
        if pos + ANCHOR < n {
            roll = roll.wrapping_sub((b[pos] as u32 + 1).wrapping_mul(top)).wrapping_mul(MUL).wrapping_add(b[pos + ANCHOR] as u32 + 1);
        }
        pos += 1;
    }
    if copies.is_empty() {
        return None;
    }
    let layer = if copies.iter().any(|x| x.2 < DEDUP_MIN) { LAYER_COPIES } else { LAYER_DEDUP };
    let (mut out, mut side, mut p) = (Vec::with_capacity(n), Vec::new(), 0);
    let (mut c, mut m) = (Rc::encoder(), CopyModel::new());
    put_varint(&mut side, copies.len() as u64);
    for &(a, src, l) in &copies {
        out.extend_from_slice(&b[p..a]);
        if layer == LAYER_COPIES {
            m.code(&mut c, [(a - p) as u32, ((l - SHORT_MIN) / ALIGN) as u32, (a - src) as u32]);
        } else {
            put_varint(&mut side, (a - p) as u64);
            put_varint(&mut side, (l - DEDUP_MIN) as u64);
            put_varint(&mut side, (a - src) as u64);
        }
        p = a + l;
    }
    out.extend_from_slice(&b[p..]);
    if layer == LAYER_COPIES {
        side.extend(c.finish());
    }
    h.remap(&copies.iter().map(|&(at, _, del)| Edit { at, del, ins: 0 }).collect::<Vec<_>>());
    Some((layer, out, side))
}
pub(crate) fn dedup_inverse(layer: u8, t: &[u8], side: &[u8], out: &mut [u8]) -> Res<()> {
    let mut r = Rd::new(side);
    let mut t = Rd::new(t);
    let mut o = 0;
    let count = r.varint()?;
    let new = layer == LAYER_COPIES;
    if new && count > (out.len() / SHORT_MIN) as u64 {
        return Err(Fail::Corrupt);
    }
    let (mut c, mut m) = (Rc::decoder(if new { r.bytes(r.left() as u64)? } else { &[] }), CopyModel::new());
    for _ in 0..count {
        let (gap, len, dist) = if new {
            let [gap, len, dist] = m.code(&mut c, [0; 3]);
            c.check()?;
            (gap as u64, len as u64 * ALIGN as u64 + SHORT_MIN as u64, dist as u64)
        } else {
            (r.varint()?, r.varint()?.checked_add(DEDUP_MIN as u64).ok_or(Fail::Corrupt)?, r.varint()?)
        };
        if gap > (out.len() - o) as u64 {
            return Err(Fail::Corrupt);
        }
        let from = t.bytes(gap)?;
        out[o..o + from.len()].copy_from_slice(from);
        o += from.len();
        if len > (out.len() - o) as u64 || dist > o as u64 || dist < len {
            return Err(Fail::Corrupt);
        }
        let (len, dist) = (len as usize, dist as usize);
        out.copy_within(o - dist..o - dist + len, o);
        o += len;
    }
    if t.left() != out.len() - o || r.left() != 0 {
        return Err(Fail::Corrupt);
    }
    out[o..].copy_from_slice(&t.b[t.pos..]);
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn branches() {
        let s: Vec<u8> = (0..4003u32).map(|i| [0xe8, i as u8, 0, 3, 0xff, 0x97, 0, 0x94][(i % 8) as usize]).collect();
        let mut t = s.clone();
        arm64(&mut t, false);
        assert!(t != s);
        arm64(&mut t, true);
        assert!(t == s);
        x86_inverse(&mut [0xe8; 4]);
        x86_inverse(&mut []);
    }

    #[test]
    fn repeats() {
        let noise: Vec<u8> = (0..30000u32).map(|i| (i.wrapping_mul(0x9E37_79B1) >> 13) as u8).collect();
        let mut s = noise.clone();
        s.extend_from_slice(&noise[1000..9501]);
        s.extend_from_slice(b"middle");
        s.extend_from_slice(&noise[5..2060]);
        for (groups, kind, left) in [(1, LAYER_DEDUP, 2100), (4, LAYER_COPIES, 40)] {
            s.extend_from_slice(&noise[100..500]);
            let (layer, t, side) = dedup_forward(&s, groups, &mut Hints::default()).unwrap();
            assert!(layer == kind && t.len() < noise.len() + left + 440);
            let mut o = vec![0; s.len()];
            dedup_inverse(layer, &t, &side, &mut o).unwrap();
            assert!(o == s);
            assert!(dedup_inverse(layer, &t[1..], &side, &mut o).is_err());
            assert!(dedup_inverse(layer, &t, &side[..2], &mut o).is_err());
        }
        assert!(dedup_forward(&noise, 1, &mut Hints::default()).is_none());
    }
}
