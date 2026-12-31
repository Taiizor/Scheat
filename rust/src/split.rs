//! x86 machine code. Calls, jumps and (in 64-bit code) data accesses contain an address
//! relative to the instruction, so the same target looks different everywhere it is used.
//! This layer makes these addresses absolute and moves them out of the code into three
//! streams: calls, jumps, data. The code without them repeats far better, and so do the
//! addresses among themselves.

use crate::common::*;
use crate::media::*;
use crate::thread::parallel_map;

/// Code is recognised, and described, in blocks.
const BLOCK: usize = 4096;
/// Addresses further away than this are not touched.
const REACH: u32 = 1 << 27;
const CALLS: usize = 0;
const JUMPS: usize = 1;
const DATA: usize = 2;
const STREAMS: usize = 3;
const CONTEXTS: usize = 258 + 256;

/// Opcodes that are often followed by a ModRM byte and an address. 1: one-byte opcodes,
/// 2: after 0x0f.
static OPCODES: [u8; 256] = {
    const ONE: [u8; 23] =
        [0x03, 0x0b, 0x23, 0x2b, 0x33, 0x38, 0x39, 0x3a, 0x3b, 0x63, 0x80, 0x81, 0x83, 0x85, 0x88, 0x89, 0x8a, 0x8b, 0x8d, 0xc6, 0xc7, 0xf6, 0xff];
    const TWO: [u8; 25] =
        [0x10, 0x11, 0x12, 0x16, 0x28, 0x29, 0x2e, 0x2f, 0x54, 0x57, 0x58, 0x59, 0x5c, 0x5e, 0x6e, 0x6f, 0x7f, 0xaf, 0xb1, 0xb6, 0xb7, 0xbe, 0xbf, 0xc1, 0xef];
    let mut op = [0; 256];
    let mut i = 0;
    while i < ONE.len() {
        op[ONE[i] as usize] |= 1;
        i += 1;
    }
    i = 0;
    while i < TWO.len() {
        op[TWO[i] as usize] |= 2;
        i += 1;
    }
    op
};
/// May an address follow the byte `x`, which comes after `q` and `p`? Returns its stream
/// and the context for the decision.
#[inline(always)]
fn follows(q: u8, p: u8, x: u8, x64: bool) -> Option<(usize, usize)> {
    if x == 0xe8 {
        Some((CALLS, p as usize))
    } else if x == 0xe9 {
        Some((JUMPS, 256))
    } else if p == 0x0f && x & 0xf0 == 0x80 {
        Some((JUMPS, 257))
    } else if x64 && x & 0xc7 == 5 && OPCODES[p as usize] & (if q == 0x0f { 3 } else { 1 }) != 0 {
        Some((DATA, 258 + p as usize)) // RIP-relative
    } else {
        None
    }
}
/// 0, -4: left to the linker.
fn plausible(r: u32) -> bool {
    r != 0 && r != 0xffff_fffc && r.wrapping_add(REACH) < 2 * REACH
}

// ---------- recognising code ----------
/// Blocks per job.
const LOOK: usize = 256;
#[derive(Clone, Copy)]
struct Look {
    good: u8,
    code: bool,
    /// Much 64-bit code.
    wide: bool,
}
fn look(b: &[u8], k: usize) -> Look {
    let stop = ((k + 1) * BLOCK).min(b.len().saturating_sub(7));
    let (mut at, mut all, mut wide) = ([0u32; 4], 0u32, 0u32); // at: short distances by position
    let mut near = |i: usize, top: u8| {
        all += 1;
        at[i & 3] += (top.wrapping_add(1) < 2) as u32; // top byte of a short distance, either way
    };
    if k * BLOCK < stop {
        for (i, w) in b[k * BLOCK..stop + 7].windows(8).enumerate() {
            let (x, y) = (w[0], w[1]);
            if x & 254 == 0xe8 {
                near(i, w[4]);
            } else if (x == 0x0f && y & 0xf0 == 0x80) || (x == 0xff && y == 0x15) {
                near(i, w[5]);
            } else if x & 0xf8 == 0x48 && matches!(y, 0x8b | 0x8d | 0x89) {
                wide += 1;
                if w[2] & 0xc7 == 5 {
                    near(i, w[6]);
                }
            }
        }
    }
    let good: u32 = at.iter().sum();
    // most of them at the same position modulo 4: numbers, or code of another processor
    let uneven = at.iter().any(|x| x * 2 > good);
    Look { good: good.min(255) as u8, code: good >= 10 && good * 3 >= all && !uneven, wide: wide >= 24 }
}
/// Marks the blocks that contain code.
fn find_code(threads: usize, b: &[u8], h: &Hints) -> Vec<Look> {
    let blocks = b.len().div_ceil(BLOCK);
    let mut k: Vec<Look> =
        parallel_map(threads, blocks.div_ceil(LOOK), |j| (j * LOOK..((j + 1) * LOOK).min(blocks)).map(|i| look(b, i)).collect::<Vec<_>>()).concat();
    for i in 0..blocks {
        if k[i].code && h.at(i * BLOCK, ((i + 1) * BLOCK).min(b.len())).is_some() {
            k[i].code = false;
        }
    }
    // the edges of code, and small gaps
    for i in 1..blocks {
        k[i].code |= k[i - 1].code && k[i].good >= 4;
    }
    for i in (0..blocks - 1).rev() {
        k[i].code |= k[i + 1].code && k[i].good >= 4;
    }
    for i in 1..blocks - 1 {
        k[i].code |= k[i - 1].code && (k[i + 1].code || (i + 2 < blocks && k[i + 2].code));
    }
    k
}

// ---------- the layer ----------
/// Returns the data and the side information: number of regions; for each the gap before it
/// and its length * 2 + 64-bit, in blocks; the number of addresses in each stream; then,
/// coded, whether an address was moved, wherever one may follow.
pub(crate) fn split_forward(threads: usize, b: &[u8], h: &mut Hints) -> Option<(Vec<u8>, Vec<u8>)> {
    let n = b.len();
    if n < BLOCK {
        return None;
    }
    let kind = find_code(threads, b, h);
    let mut c = Rc::encoder();
    let mut flag = [Prob::INIT; CONTEXTS];
    let mut adr: [Vec<u8>; STREAMS] = Default::default();
    let (mut list, mut ed) = (Vec::new(), Vec::new());
    let mut t = Vec::with_capacity(n + 3);
    let (mut done, mut k) = (0, 0);
    while k < kind.len() {
        if !kind[k].code {
            k += 1;
            continue;
        }
        let first = k;
        k += kind[k..].iter().take_while(|x| x.code).count();
        let wide = kind[first..k].iter().filter(|x| x.wide).count();
        let x64 = wide * 4 > k - first;
        let (a, end) = (first * BLOCK, (k * BLOCK).min(n));
        t.extend_from_slice(&b[done..a]);
        let before = t.len();
        let (mut q, mut p) = if a > 0 { (b[a - 2], b[a - 1]) } else { (0, 0) };
        let mut i = a;
        while i < end {
            let x = b[i];
            t.push(x);
            i += 1;
            if end - i >= 4 {
                if let Some((s, ctx)) = follows(q, p, x, x64) {
                    let r = le32(b, i);
                    if c.prob(&mut flag[ctx], plausible(r)) {
                        i += 4;
                        adr[s].extend_from_slice(&r.wrapping_add(i as u32).to_be_bytes());
                        (q, p) = (b[i - 2], b[i - 1]);
                        continue;
                    }
                }
            }
            (q, p) = (p, x);
        }
        put_varint(&mut list, (first - done.div_ceil(BLOCK)) as u64);
        put_varint(&mut list, ((k - first) as u64) << 1 | x64 as u64);
        ed.push(Edit { at: a, del: end - a, ins: t.len() - before });
        done = end;
    }
    if adr.iter().map(Vec::len).sum::<usize>() < 4 * 64 {
        return None;
    }
    t.extend_from_slice(&b[done..]);
    t.resize(t.len().next_multiple_of(4), 0); // keep the addresses aligned
    let mut side = Vec::new();
    put_varint(&mut side, ed.len() as u64);
    side.extend(list);
    for s in &adr {
        put_varint(&mut side, s.len() as u64 / 4);
        t.extend_from_slice(s);
    }
    side.extend(c.finish());
    h.remap(&ed);
    Some((t, side))
}

pub(crate) fn split_inverse(t: &[u8], side: &[u8], out: &mut [u8]) -> Res<()> {
    let org = out.len();
    let mut r = Rd::new(side);
    let regions = r.varint()?;
    if regions > (org / BLOCK) as u64 + 1 {
        return Err(Fail::Corrupt);
    }
    let mut list = Vec::new();
    for _ in 0..regions {
        list.push((r.varint()?, r.varint()?));
    }
    let (mut count, mut sum) = ([0; STREAMS], 0);
    for k in &mut count {
        let v = r.varint()?;
        if v > (org / 4 - sum) as u64 {
            return Err(Fail::Corrupt);
        }
        *k = v as usize;
        sum += *k;
    }
    let rest = org - 4 * sum; // all but the addresses
    let code = rest.next_multiple_of(4);
    if t.len() != code + 4 * sum {
        return Err(Fail::Corrupt);
    }
    let (code, mut tail) = t.split_at(code);
    let mut adr = [&tail[..0]; STREAMS];
    for (a, k) in adr.iter_mut().zip(count) {
        (*a, tail) = tail.split_at(4 * k);
    }
    let mut code = Rd::new(&code[..rest]);
    let mut c = Rc::decoder(r.bytes(r.left() as u64)?);
    let mut flag = [Prob::INIT; CONTEXTS];
    let mut o = 0usize;
    for k in 0..=list.len() {
        let (mut a, mut end, mut x64) = (org, org, false);
        if let Some(&(gap, v)) = list.get(k) {
            let limit = (org / BLOCK) as u64;
            if gap > limit || v >> 1 > limit + 1 || (o.div_ceil(BLOCK) as u64 + gap) * BLOCK as u64 > org as u64 {
                return Err(Fail::Corrupt);
            }
            a = (o.div_ceil(BLOCK) + gap as usize) * BLOCK;
            end = (a + (v >> 1) as usize * BLOCK).min(org);
            x64 = v & 1 != 0;
        }
        out[o..a].copy_from_slice(code.bytes((a - o) as u64)?);
        o = a;
        let (mut q, mut p) = if o > 0 { (out[o - 2], out[o - 1]) } else { (0, 0) };
        while o < end {
            let x = code.u8()?;
            out[o] = x;
            o += 1;
            if end - o >= 4 {
                if let Some((s, ctx)) = follows(q, p, x, x64) {
                    if c.prob(&mut flag[ctx], false) {
                        c.check()?;
                        let Some((v, more)) = adr[s].split_first_chunk::<4>() else { return Err(Fail::Corrupt) };
                        adr[s] = more;
                        let v = u32::from_be_bytes(*v).wrapping_sub(o as u32 + 4);
                        out[o..o + 4].copy_from_slice(&v.to_le_bytes());
                        o += 4;
                        (q, p) = (out[o - 2], out[o - 1]);
                        continue;
                    }
                }
            }
            (q, p) = (p, x);
        }
    }
    c.check()?;
    if adr.iter().any(|a| !a.is_empty()) || code.left() != 0 {
        return Err(Fail::Corrupt);
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn roundtrip() {
        let mut s = vec![7u8; 5000];
        while s.len() < 60000 {
            let i = s.len() as i32;
            let target = [90000, 91234, 3][(i % 3) as usize];
            s.extend([0x48, 0x8b, 0x05]);
            s.extend((target - i - 7).to_le_bytes());
            s.extend([0x0f, 0x84]);
            s.extend((target - i - 13).to_le_bytes());
            s.extend([0xe8, 0, 0, 0, 0, 0x90, 0xe8, 1, 2, 3, 4]);
        }
        let (t, side) = split_forward(2, &s, &mut Hints::default()).unwrap();
        assert!(t.len() < s.len() + 4);
        let mut o = vec![0; s.len()];
        split_inverse(&t, &side, &mut o).unwrap();
        assert!(o == s);
        assert!(split_inverse(&t[1..], &side, &mut o).is_err());
        for k in 0..12 {
            let _ = split_inverse(&t, &side[..k], &mut o); // no panic
        }
        assert!(split_forward(1, &[0xe8; 10000], &mut Hints::default()).is_none());
    }
}
