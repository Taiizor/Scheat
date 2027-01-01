//! ARM64 machine code. Like [`split`](crate::split), this layer makes addresses absolute
//! and moves them into streams of their own: calls (BL), distant jumps (B), data (ADRP). An
//! ADRP holds only the 4 KB page; the rest of the address is in one of the next instructions
//! and is moved along. The instructions stay where they are, with the opcode as the first
//! byte instead of the last.

use crate::common::*;
use crate::media::*;
use crate::thread::parallel_map;

/// Code is recognised, and described, in blocks.
const BLOCK: usize = 4096;
/// So many instructions after ADRP may hold the rest.
const WINDOW: usize = 8;
/// Shorter jumps (in instructions) are left alone.
const NEAR_JUMP: u32 = 256;
const PAGE: u32 = 4096;
/// Instructions per page.
const PER_PAGE: u32 = PAGE / 4;
const CALLS: usize = 0;
const JUMPS: usize = 1;
const DATA: usize = 2;
const STREAMS: usize = 3;
// what is left of an instruction whose address was moved
const CALL: u32 = 0x9400_0000;
const JUMP: u32 = 0x1400_0000;
const ADRP_KEPT: u32 = 0x9f00_001f;
const OFFSET_BITS: u32 = 4095 << 10;

fn is_adrp(w: u32) -> bool {
    w & 0x9f00_0000 == 0x9000_0000
}
fn reg_d(w: u32) -> usize {
    (w & 31) as usize
}
fn reg_n(w: u32) -> usize {
    (w >> 5 & 31) as usize
}
fn imm26(w: u32) -> i32 {
    (w << 6) as i32 >> 6
}
fn imm21(w: u32) -> i32 {
    (((w >> 5 & 0x7_ffff) << 2 | w >> 29 & 3) << 11) as i32 >> 11
}
fn offset(w: u32) -> u32 {
    w >> 10 & 4095
}
/// ADD, load or store with a 12-bit offset: how far must the offset be shifted?
fn offset_shift(w: u32) -> Option<u32> {
    if w & 0xffc0_0000 == 0x9100_0000 {
        return Some(0);
    }
    let s = (w >> 30) + if w & 0x0480_0000 == 0x0480_0000 { 4 } else { 0 };
    (w & 0x3b00_0000 == 0x3900_0000 && s <= 4).then_some(s)
}

// ---------- recognising code ----------
/// Blocks per job.
const LOOK: usize = 256;
#[derive(Clone, Copy)]
struct Block {
    /// Percent of usual opcodes.
    score: u32,
    /// What hardly occurs in other data.
    signs: u32,
    /// Where instructions start, modulo 4.
    phase: usize,
    code: bool,
}
static USUAL: [u8; 32] = [
    0x14, 0x17, 0x1e, 0x2a, 0x39, 0x3d, 0x4e, 0x52, 0x54, 0x6b, 0x6e, 0x71, 0x8b, 0x90, 0x91, 0x94, 0x97, 0xa9, 0xaa, 0xad, 0xb0, 0xb4, 0xb9, 0xd0, 0xd1, 0xd2,
    0xd6, 0xeb, 0xf0, 0xf1, 0xf8, 0xf9,
];

fn look(b: &[u8], k: usize, usual: &[u8; 256]) -> Block {
    let (a, end) = (k * BLOCK, ((k + 1) * BLOCK).min(b.len()));
    let mut c = [0u32; 4];
    for (i, &x) in (a..).zip(&b[a..end]) {
        c[(i + 1) & 3] += usual[x as usize] as u32;
    }
    let phase = (1..4).fold(0, |f, i| if c[i] > c[f] { i } else { f });
    let mut signs = 0;
    for i in (a + phase..end).step_by(4).take_while(|i| i + 4 <= b.len()) {
        let w = le32(b, i);
        // RET; STP or LDP of x29 and x30 on the stack
        signs += (w == 0xd65f_03c0 || w & 0xfe00_7fff == 0xa800_7bfd) as u32;
        if is_adrp(w) && i + 8 <= b.len() {
            let x = le32(b, i + 4);
            signs += (reg_n(x) == reg_d(w) && offset_shift(x).is_some()) as u32;
        }
    }
    Block { score: c[phase] * 400 / (end - a) as u32, signs, phase, code: false }
}
fn find_code(threads: usize, b: &[u8], h: &Hints) -> Vec<Block> {
    let blocks = b.len().div_ceil(BLOCK);
    let mut usual = [0; 256];
    for x in USUAL {
        usual[x as usize] = 1;
    }
    let mut k: Vec<Block> =
        parallel_map(threads, blocks.div_ceil(LOOK), |j| (j * LOOK..((j + 1) * LOOK).min(blocks)).map(|i| look(b, i, &usual)).collect::<Vec<_>>()).concat();
    for (i, x) in k.iter_mut().enumerate() {
        x.code = x.score >= 45 && x.signs >= 4 && h.at(i * BLOCK, ((i + 1) * BLOCK).min(b.len())).is_none();
    }
    // the edges of code, and small gaps
    for i in 1..blocks {
        k[i].code |= k[i].score >= 30 && k[i - 1].code && k[i].phase == k[i - 1].phase;
    }
    for i in (0..blocks - 1).rev() {
        k[i].code |= k[i].score >= 30 && k[i + 1].code && k[i].phase == k[i + 1].phase;
    }
    for i in 1..blocks - 1 {
        let p = k[i - 1];
        if !k[i].code && p.code && k[i + 1..blocks.min(i + 3)].iter().any(|x| x.code && x.phase == p.phase) {
            (k[i].code, k[i].phase) = (true, p.phase);
        }
    }
    k
}
/// Where do pages begin? Two uses of the same address in different pages differ by one in
/// ADRP. Returns the position of the instruction at the start of `b` in its page, in
/// instructions.
fn page_offset(b: &[u8]) -> Res<u32> {
    const N: u32 = PER_PAGE;
    let mut vote = vec![0i32; N as usize + 1];
    let mut last = zeroed::<(u32, i32)>(4096)?; // position + 1, page
    for (at, p) in (1u32..).zip(b.windows(8).step_by(4)) {
        let (w, x) = (le32(p, 0), le32(p, 4));
        let Some(s) = offset_shift(x) else { continue };
        if !is_adrp(w) || reg_n(x) != reg_d(w) {
            continue;
        }
        let last = &mut last[(offset(x) << s & 4095) as usize];
        let page = imm21(w);
        if last.0 != 0 {
            let d = at - last.0;
            let (less, q) = (last.1 - page, (d / N) as i32);
            if d % N != 0 && q < 16 && (less == q || less == q + 1) {
                // a boundary in (u, v], or none there
                let (u, v) = (((last.0 - 1) % N) as usize, ((at - 1) % N) as usize);
                let y = if less == q { -1 } else { 1 };
                vote[u + 1] += y;
                vote[v + 1] -= y;
                if u > v {
                    vote[0] += y;
                }
            }
        }
        *last = (at, page);
    }
    let (mut sum, mut most, mut best) = (0, 0, 0);
    for (i, v) in (0..N).zip(vote) {
        sum += v;
        if sum > most {
            (most, best) = (sum, i);
        }
    }
    Ok((N - best) % N)
}

// ---------- the layer ----------
/// The rest of an address, and how long to look for its place.
type Wait = (u32, usize);

/// Returns the data and the side information: number of regions; for each the gap before it
/// in blocks, its length in blocks * 4 + phase, [`page_offset`]; the number of addresses in
/// each stream; then, coded, whether an address was moved, wherever an instruction looks
/// like it.
pub(crate) fn arm64_forward(threads: usize, b: &[u8], h: &mut Hints) -> Res<Option<(Vec<u8>, Vec<u8>)>> {
    let n = b.len();
    if n < BLOCK {
        return Ok(None);
    }
    let kind = find_code(threads, b, h);
    if !kind.iter().any(|x| x.code) {
        return Ok(None);
    }
    let mut c = Rc::encoder();
    let mut flag = [Prob::INIT; STREAMS];
    let mut adr: [Vec<u8>; STREAMS] = Default::default();
    let (mut list, mut found) = (Vec::new(), Vec::new());
    let mut t = b.to_vec();
    let (mut done, mut k) = (0usize, 0);
    while k < kind.len() {
        if !kind[k].code {
            k += 1;
            continue;
        }
        let (first, phase) = (k, kind[k].phase);
        k += kind[k..].iter().take_while(|x| x.code && x.phase == phase).count();
        let end = (k * BLOCK).min(n);
        let a = (first * BLOCK + phase).min(end);
        let page = page_offset(&b[a..end])?;
        let mut wait: [Wait; 32] = [(0, 0); 32];
        for i in (a..end).step_by(4).take_while(|i| i + 4 <= end) {
            let mut w = le32(b, i);
            let pc = ((i - a) / 4) as u32 + page + first as u32 * PER_PAGE;
            if w >> 26 == CALL >> 26 {
                if c.prob(&mut flag[CALLS], w != CALL) {
                    adr[CALLS].extend_from_slice(&pc.wrapping_add(imm26(w) as u32).to_be_bytes());
                    w = CALL;
                }
            } else if w >> 26 == JUMP >> 26 {
                let d = imm26(w) as u32;
                if w == JUMP {
                    c.prob(&mut flag[JUMPS], false);
                } else if d.wrapping_add(NEAR_JUMP) > 2 * NEAR_JUMP {
                    c.prob(&mut flag[JUMPS], true);
                    adr[JUMPS].extend_from_slice(&pc.wrapping_add(d).to_be_bytes());
                    w = JUMP;
                }
            } else if is_adrp(w) {
                let (r, to) = (reg_d(w), (pc / PER_PAGE).wrapping_add(imm21(w) as u32));
                wait[r].1 = 0;
                if w & !ADRP_KEPT == 0 {
                    c.prob(&mut flag[DATA], false);
                } else if to < 1 << 20 {
                    // within the 4 GB that the stream can express
                    c.prob(&mut flag[DATA], true);
                    let mut rest = 0;
                    for j in (i + 4..=i + 4 * WINDOW).step_by(4).take_while(|j| j + 4 <= end) {
                        let x = le32(b, j);
                        if is_adrp(x) && reg_d(x) == r {
                            break;
                        }
                        let Some(s) = offset_shift(x) else { continue };
                        if reg_n(x) == r {
                            if offset(x) << s < PAGE {
                                rest = offset(x) << s;
                                wait[r].1 = j;
                            }
                            break;
                        }
                    }
                    adr[DATA].extend_from_slice(&(to * PAGE | rest).to_be_bytes());
                    w &= ADRP_KEPT;
                }
            } else if i > 0 && wait[reg_n(w)].1 == i {
                w &= !OFFSET_BITS;
            }
            t[i..i + 4].copy_from_slice(&w.to_be_bytes());
        }
        put_varint(&mut list, (first - done.div_ceil(BLOCK)) as u64);
        put_varint(&mut list, ((k - first) as u64) << 2 | phase as u64);
        put_varint(&mut list, page as u64);
        found.push((first * BLOCK + phase, end, PAR_ARM64 | phase as u32));
        done = end;
    }
    if adr.iter().map(Vec::len).sum::<usize>() < 4 * 64 {
        return Ok(None);
    }
    t.resize(n.next_multiple_of(4), 0); // keep the addresses aligned
    let mut side = Vec::new();
    put_varint(&mut side, found.len() as u64);
    side.extend(list);
    for s in &adr {
        put_varint(&mut side, s.len() as u64 / 4);
        t.extend_from_slice(s);
    }
    side.extend(c.finish());
    h.add_code(found);
    Ok(Some((t, side)))
}

pub(crate) fn arm64_inverse(t: &[u8], side: &[u8], out: &mut [u8]) -> Res<()> {
    let org = out.len();
    let limit = (org / BLOCK) as u64;
    let mut r = Rd::new(side);
    let regions = r.varint()?;
    if regions > limit + 1 {
        return Err(Fail::Corrupt);
    }
    let mut list = Vec::new();
    for _ in 0..regions {
        list.push((r.varint()?, r.varint()?, r.varint()?));
    }
    let Some((t, mut tail)) = t.split_at_checked(org.next_multiple_of(4)) else { return Err(Fail::Corrupt) };
    if tail.len() % 4 != 0 {
        return Err(Fail::Corrupt);
    }
    let mut adr = [&tail[..0]; STREAMS];
    for a in &mut adr {
        let k = r.varint()?;
        if k > tail.len() as u64 / 4 {
            return Err(Fail::Corrupt);
        }
        (*a, tail) = tail.split_at(4 * k as usize);
    }
    if !tail.is_empty() {
        return Err(Fail::Corrupt);
    }
    let mut next = |s: usize| {
        let (v, more) = adr[s].split_first_chunk::<4>().ok_or(Fail::Corrupt)?;
        adr[s] = more;
        Ok(u32::from_be_bytes(*v))
    };
    let mut c = Rc::decoder(r.bytes(r.left() as u64)?);
    let mut flag = [Prob::INIT; STREAMS];
    out.copy_from_slice(&t[..org]);
    let mut done = 0usize;
    for (gap, v, page) in list {
        let first = done.div_ceil(BLOCK) as u64;
        if gap > limit || v >> 2 > limit + 1 || (first + gap) * BLOCK as u64 > org as u64 || page >= PER_PAGE as u64 {
            return Err(Fail::Corrupt);
        }
        let first = (first + gap) as usize;
        let end = ((first + (v >> 2) as usize) * BLOCK).min(org);
        let a = first * BLOCK + (v & 3) as usize;
        let mut wait: [Wait; 32] = [(0, 0); 32];
        for i in (a..end).step_by(4).take_while(|i| i + 4 <= end) {
            let mut w = be32(t, i);
            let pc = ((i - a) / 4) as u32 + page as u32 + first as u32 * PER_PAGE;
            if w == CALL || w == JUMP {
                let s = if w == CALL { CALLS } else { JUMPS };
                if c.prob(&mut flag[s], false) {
                    w |= next(s)?.wrapping_sub(pc) & 0x3ff_ffff;
                }
            } else if is_adrp(w) {
                wait[reg_d(w)].1 = 0;
                if w & !ADRP_KEPT == 0 && c.prob(&mut flag[DATA], false) {
                    let x = next(DATA)?;
                    let d = (x / PAGE).wrapping_sub(pc / PER_PAGE);
                    wait[reg_d(w)] = (x % PAGE, i + 4 * WINDOW);
                    w |= (d & 3) << 29 | (d >> 2 & 0x7_ffff) << 5;
                }
            } else if wait[reg_n(w)].1 != 0 && wait[reg_n(w)].1 >= i {
                if let Some(s) = offset_shift(w) {
                    let wait = &mut wait[reg_n(w)];
                    if offset(w) == 0 {
                        w |= wait.0 >> s << 10;
                    }
                    wait.1 = 0;
                }
            }
            out[i..i + 4].copy_from_slice(&w.to_le_bytes());
        }
        c.check()?;
        done = end;
    }
    if adr.iter().any(|a| !a.is_empty()) { Err(Fail::Corrupt) } else { Ok(()) }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn roundtrip() {
        let mut s = b"text in front. ".repeat(300); // 4500 bytes: instructions start anywhere
        while s.len() < 60000 {
            let i = (s.len() / 4) as u32;
            let (target, r) = ([90000, 91234, 3][(i % 3) as usize] - i, i % 29);
            let pages = (50 + i % 7).wrapping_sub((i + 125) / PER_PAGE);
            for w in [
                0xa9bf_7bfd, // STP
                CALL | target & 0x3ff_ffff,
                0x9000_0000 | (pages & 3) << 29 | (pages >> 2 & 0x7_ffff) << 5 | r,
                0xaa00_03e0,
                0xf940_0000 | (i % 64) << 10 | r << 5,
                JUMP | (target + 3) & 0x3ff_ffff,
                0xd65f_03c0, // RET
            ] {
                s.extend(w.to_le_bytes());
            }
        }
        let (t, side) = arm64_forward(2, &s, &mut Hints::default()).unwrap().unwrap();
        let mut o = vec![0; s.len()];
        arm64_inverse(&t, &side, &mut o).unwrap();
        assert!(o == s);
        assert!(arm64_inverse(&t[1..], &side, &mut o).is_err());
        for k in 0..12 {
            let _ = arm64_inverse(&t, &side[..k], &mut o); // no panic
        }
        assert!(arm64_forward(1, &[0x55; 10000], &mut Hints::default()).unwrap().is_none());
    }
}
