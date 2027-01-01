//! Removal of long repeats, and the branch filter of old archives.

use crate::common::*;
use crate::frame::{LAYER_COPIES, LAYER_DEDUP};
use crate::media::*;

// ---------- branch filter ----------
// Only for old archives: relative call targets were made absolute, in place. Encoders used
// it for x86 before 1.2 and for ARM64 before 1.3; `split` and `arm64` do this better now.

const X86: u64 = 1;
const ARM64: u64 = 2;

/// The encoder walked backwards.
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
fn arm64_inverse(p: &mut [u8]) {
    for (i, q) in (0u32..).zip(p.chunks_exact_mut(4)) {
        let v = le32(q, 0);
        if v >> 26 == 0x25 {
            q.copy_from_slice(&(0x25 << 26 | v.wrapping_sub(i) & 0x3ff_ffff).to_le_bytes()); // BL
        }
    }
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
            ARM64 => arm64_inverse(&mut b[a..end]),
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
                if l >= min && (l >= 4 * SEG || h.at(a, a + l.min(SEG)).is_none_or(|x| x.par >= PAR_CODE)) {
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
