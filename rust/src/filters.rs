//! Branch filter for executables, and removal of long repeats.

use crate::common::*;
use crate::media::*;

// ---------- branch filter ----------
// Calls and jumps hold distances relative to their own position. Turned into
// absolute targets, calls of the same function look the same everywhere.

#[derive(Clone, Copy, PartialEq)]
enum Arch {
    X86 = 1,
    Arm64 = 2,
}
struct Code {
    a: usize,
    len: usize,
    arch: Arch,
}

fn x86(p: &mut [u8], inverse: bool) {
    // the encoder walks backwards, the decoder forwards: each sees what the other saw
    let last = p.len().saturating_sub(4);
    for k in 0..last {
        let i = if inverse { k } else { last - 1 - k };
        let q = &mut p[i..i + 5];
        if q[0] & 254 == 0xe8 && q[4].wrapping_add(1) & 254 == 0 {
            let v = q[1] as u32 | (q[2] as u32) << 8 | (q[3] as u32) << 16;
            let v = if inverse { v.wrapping_sub(i as u32) } else { v.wrapping_add(i as u32) };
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
impl Code {
    fn filter(&self, b: &mut [u8], inverse: bool) {
        let p = &mut b[self.a..self.a + self.len];
        match self.arch {
            Arch::X86 => x86(p, inverse),
            Arch::Arm64 => arm64(p, inverse),
        }
    }
}

/// Code sections of the executable at `i`, at most 96. `i + 256 < b.len()`.
fn code_regions(b: &[u8], i: usize) -> Vec<Code> {
    let mut out = Vec::new();
    let p = &b[i..];
    let m = p.len() as u64;
    let mut add = |off: u32, len: u32, arch| {
        if off as u64 <= m && len as u64 <= m - off as u64 {
            out.push(Code { a: i + off as usize, len: len as usize, arch });
        }
    };
    if has(p, 0, b"MZ") {
        // Windows: PE
        let pe = le32(p, 60) as usize;
        if !(64..=4096).contains(&pe) || pe + 24 > p.len() || !has(p, pe, b"PE\0\0") {
            return out;
        }
        let (mach, ns, opt) = (le16(p, pe + 4), le16(p, pe + 6) as usize, le16(p, pe + 20) as usize);
        let arch = match mach {
            0x14c | 0x8664 => Arch::X86,
            0xaa64 => Arch::Arm64,
            _ => return out,
        };
        for k in 0..ns.min(96) {
            let s = pe + 24 + opt + 40 * k;
            if s + 40 > p.len() {
                break;
            }
            if le32(p, s + 36) & 0x20 != 0 {
                add(le32(p, s + 20), le32(p, s + 16), arch); // IMAGE_SCN_CNT_CODE
            }
        }
    } else if has(p, 0, b"\x7fELF") && p[5] == 1 {
        // Linux and others: little-endian ELF
        let w64 = p[4] == 2;
        let arch = match le16(p, 18) {
            3 | 62 => Arch::X86,
            183 => Arch::Arm64,
            _ => return out,
        };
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
                add(le32(p, s + if w64 { 8 } else { 4 }), le32(p, s + if w64 { 32 } else { 16 }), arch); // PT_LOAD, executable
            }
        }
    } else if le32(p, 0) == 0xfeed_facf {
        // macOS: 64-bit Mach-O
        let arch = match le32(p, 4) {
            0x0100_0007 => Arch::X86,
            0x0100_000c => Arch::Arm64,
            _ => return out,
        };
        let mut s = 32;
        for _ in 0..le32(p, 16).min(64) {
            if s + 72 > p.len() {
                break;
            }
            let l = le32(p, s + 4) as usize;
            if le32(p, s) == 0x19 && has(p, s + 8, b"__TEXT\0") {
                add(le32(p, s + 40), le32(p, s + 48), arch);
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
                c.filter(b.to_mut(), false); // never touches the caller's data
                put_varint(&mut list, (c.a - end) as u64);
                put_varint(&mut list, (c.len as u64) << 2 | c.arch as u64);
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
        let arch = match v & 3 {
            1 => Arch::X86,
            2 => Arch::Arm64,
            _ => return Err(Fail::Corrupt),
        };
        let c = Code { a: end + gap as usize, len: len as usize, arch };
        c.filter(b, true);
        end = c.a + c.len;
    }
    if r.left() != 0 { Err(Fail::Corrupt) } else { Ok(()) }
}

// ---------- long repeats ----------
// Blocks are coded in parallel and cannot see each other. Copies of
// DEDUP_MIN bytes or more are therefore taken out first, wherever they are.

const DEDUP_MIN: usize = 2048;
/// One anchor per block; matches are found at any offset.
const DEDUP_BLOCK: usize = 64;

/// Runs and simple patterns compress well anyway.
fn worth_anchoring(p: &[u8]) -> bool {
    let mut kinds = ByteSet::default();
    kinds.add(p);
    kinds.len() >= 12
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

/// Returns the shortened data and the side information.
pub(crate) fn dedup_forward(b: &[u8], h: &mut Hints) -> Option<(Vec<u8>, Vec<u8>)> {
    let n = b.len();
    if n < 2 * DEDUP_MIN {
        return None;
    }
    let mut bits = 10;
    while bits < 22 && (DEDUP_BLOCK as u64) << bits < 2 * n as u64 {
        bits += 1;
    }
    let mut tab = vec![0u32; 1 << bits]; // block number + 1
    const MUL: u32 = 0x2F0B_4C47;
    let top = MUL.wrapping_pow(DEDUP_BLOCK as u32 - 1);
    let mut roll = 0u32;
    let mut ed = Vec::new();
    let mut list = Vec::new();
    let (mut done, mut pos) = (0, 0);
    let mut quiet = 0; // no lookups before this position
    let mut fresh = true;
    while pos + DEDUP_BLOCK <= n {
        let here = &b[pos..pos + DEDUP_BLOCK];
        if fresh {
            roll = here.iter().fold(0u32, |r, &x| r.wrapping_mul(MUL).wrapping_add(x as u32 + 1));
            fresh = false;
        }
        let slot = (roll.wrapping_mul(0x9E37_79B1) >> (32 - bits)) as usize;
        if tab[slot] != 0 && pos >= quiet {
            let (mut src, mut a) = ((tab[slot] as usize - 1) * DEDUP_BLOCK, pos);
            let dist = pos - src; // source and copy must not overlap
            if dist >= DEDUP_MIN && b[src..src + DEDUP_BLOCK] == *here {
                let mut l = match_len(b, src, pos, dist.min(n - pos));
                while l < dist && a > done && src > 0 && b[src - 1] == b[a - 1] {
                    a -= 1;
                    src -= 1;
                    l += 1;
                }
                // pictures and sound lose their geometry if parts disappear
                if l >= DEDUP_MIN && (l >= 4 * SEG || h.at(a, a + l.min(SEG)).is_none()) {
                    put_varint(&mut list, (a - done) as u64);
                    put_varint(&mut list, (l - DEDUP_MIN) as u64);
                    put_varint(&mut list, (a - src) as u64);
                    ed.push(Edit { at: a, del: l, ins: 0 });
                    pos = a + l;
                    done = pos;
                    fresh = true;
                    continue;
                }
                quiet = a + l; // do not measure the same match again
            }
        }
        if pos % DEDUP_BLOCK == 0 && worth_anchoring(here) {
            tab[slot] = (pos / DEDUP_BLOCK) as u32 + 1;
        }
        if pos + DEDUP_BLOCK < n {
            roll = roll.wrapping_sub((b[pos] as u32 + 1).wrapping_mul(top)).wrapping_mul(MUL).wrapping_add(b[pos + DEDUP_BLOCK] as u32 + 1);
        }
        pos += 1;
    }
    if ed.is_empty() {
        return None;
    }
    let (mut out, mut side, mut p) = (Vec::with_capacity(n), Vec::new(), 0);
    for e in &ed {
        out.extend_from_slice(&b[p..e.at]);
        p = e.at + e.del;
    }
    out.extend_from_slice(&b[p..]);
    put_varint(&mut side, ed.len() as u64);
    side.extend(list);
    h.remap(&ed);
    Some((out, side))
}
pub(crate) fn dedup_inverse(t: &[u8], side: &[u8], out: &mut [u8]) -> Res<()> {
    let mut r = Rd::new(side);
    let mut t = Rd::new(t);
    let mut o = 0;
    for _ in 0..r.varint()? {
        let gap = r.varint()?;
        let len = r.varint()?.checked_add(DEDUP_MIN as u64).ok_or(Fail::Corrupt)?;
        let dist = r.varint()?;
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
        for f in [x86, arm64] {
            let s: Vec<u8> = (0..4003u32).map(|i| [0xe8, i as u8, 0, 3, 0xff, 0x97, 0, 0x94][(i % 8) as usize]).collect();
            let mut t = s.clone();
            f(&mut t, false);
            assert!(t != s);
            f(&mut t, true);
            assert!(t == s);
        }
        x86(&mut [0xe8; 4], false);
        x86(&mut [], true);
    }

    #[test]
    fn repeats() {
        let noise: Vec<u8> = (0..30000u32).map(|i| (i.wrapping_mul(0x9E37_79B1) >> 13) as u8).collect();
        let mut s = noise.clone();
        s.extend_from_slice(&noise[1000..9001]);
        s.extend_from_slice(b"middle");
        s.extend_from_slice(&noise[5..2060]);
        let (t, side) = dedup_forward(&s, &mut Hints::default()).unwrap();
        assert!(t.len() < noise.len() + 200);
        let mut o = vec![0; s.len()];
        dedup_inverse(&t, &side, &mut o).unwrap();
        assert!(o == s);
        assert!(dedup_inverse(&t[1..], &side, &mut o).is_err());
        assert!(dedup_inverse(&t, &side[..side.len() - 1], &mut o).is_err());
        assert!(dedup_forward(&noise, &mut Hints::default()).is_none());
    }
}
