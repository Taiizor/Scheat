//! Burrows-Wheeler transform: suffix sorting by induction (Nong, Zhang, Chan), a model for
//! the result, and the way back, from eight places at once. (`bwt.c`)
//!
//! For prose, databases and the like, where it needs a tenth of the time of context mixing
//! for about the same size. A block is sorted as a whole, and its result is coded in
//! independent sections.

use crate::common::*;
use crate::thread::*;
use std::sync::Mutex;

/// Segments: 64 MB.
pub(crate) const BLOCK: usize = 2048;
/// 4 MB.
pub(crate) const SECTION: usize = 128;
/// Places where undoing the transformation starts.
pub(crate) const ROWS: usize = 8;
/// Divides a segment and a part.
const STEP: usize = 4096;

/// What decoding a block of `n` bytes needs: the rows, or a section and its model.
pub(crate) fn bwt_memory(n: u64) -> u64 {
    4 * n + 130 * SEG as u64
}
fn part_size(n: usize) -> usize {
    n / (ROWS * STEP) * STEP
}

// ---------- suffix array ----------

/// The text of the first level are bytes, later numbers: the names of substrings.
trait Symbol: Copy + Ord {
    fn index(self) -> usize;
}
impl Symbol for u8 {
    #[inline(always)]
    fn index(self) -> usize {
        self as usize
    }
}
impl Symbol for u32 {
    #[inline(always)]
    fn index(self) -> usize {
        self as usize
    }
}
const NONE: u32 = u32::MAX;

/// Where the suffixes with a certain first character end or begin.
fn buckets<T: Symbol>(s: &[T], to: &mut [u32], ends: bool) {
    to.fill(0);
    for c in s {
        to[c.index()] += 1;
    }
    let mut sum = 0;
    for x in to {
        let k = *x;
        sum += k;
        *x = if ends { sum } else { sum - k };
    }
}
/// Sorts all suffixes, given the order of those that start a run of smaller ones. The suffix
/// before another one is larger than that if its first character is, or if both are equal and
/// the other one is larger than its own next.
fn induce<T: Symbol>(s: &[T], sa: &mut [u32], to: &mut [u32]) {
    let n = s.len();
    buckets(s, to, false);
    let put = |sa: &mut [u32], to: &mut [u32], c: T, j: usize| {
        let at = &mut to[c.index()];
        sa[*at as usize] = j as u32;
        *at += 1;
    };
    put(sa, to, s[n - 1], n - 1); // before all others: nothing follows
    for i in 0..n {
        let j = sa[i].wrapping_sub(1) as usize;
        if let Some(&[c, next]) = s.get(j..).and_then(|s| s.first_chunk()) {
            if c >= next {
                put(sa, to, c, j);
            }
        }
    }
    buckets(s, to, true);
    for i in (0..n).rev() {
        let j = sa[i].wrapping_sub(1) as usize;
        if let Some(&[c, next]) = s.get(j..).and_then(|s| s.first_chunk()) {
            if c < next || (c == next && i >= to[c.index()] as usize) {
                let at = &mut to[c.index()];
                *at -= 1;
                sa[*at as usize] = j as u32;
            }
        }
    }
}
fn sort_suffixes<T: Symbol>(s: &[T], sa: &mut [u32], names: usize) -> Res<()> {
    let n = s.len();
    if n == 1 {
        sa[0] = 0;
        return Ok(());
    }
    let mut small = zeroed::<bool>(n)?; // is the suffix smaller than the next one?
    for i in (0..n - 1).rev() {
        small[i] = s[i] < s[i + 1] || (s[i] == s[i + 1] && small[i + 1]);
    }
    let starts = |i: usize| i > 0 && small[i] && !small[i - 1]; // a smaller suffix after a larger one
    let same_part = |a: usize, b: usize| {
        // from one start to the next
        for d in 0.. {
            if a + d >= n || b + d >= n || s[a + d] != s[b + d] || small[a + d] != small[b + d] {
                return false;
            }
            if d > 0 && (starts(a + d) || starts(b + d)) {
                return starts(a + d) && starts(b + d);
            }
        }
        false
    };
    let mut to = zeroed::<u32>(names)?;
    // 1. sort the parts between two starts
    buckets(s, &mut to, true);
    sa.fill(NONE);
    for i in (1..n).filter(|&i| starts(i)) {
        let at = &mut to[s[i].index()];
        *at -= 1;
        sa[*at as usize] = i as u32;
    }
    induce(s, sa, &mut to);
    // 2. number them; equal parts get the same number
    let (mut m, mut count) = (0, 0);
    for i in 0..n {
        if starts(sa[i] as usize) {
            sa[m] = sa[i];
            m += 1;
        }
    }
    sa[m..].fill(NONE);
    for i in 0..m {
        if i == 0 || !same_part(sa[i - 1] as usize, sa[i] as usize) {
            count += 1;
        }
        sa[m + sa[i] as usize / 2] = count - 1; // two starts are never next to each other
    }
    let mut k = n;
    for i in (m..n).rev() {
        if sa[i] != NONE {
            k -= 1;
            sa[k] = sa[i];
        }
    }
    // 3. the order of the starts, and with it that of everything
    let (head, part) = sa.split_at_mut(n - m);
    if (count as usize) < m {
        sort_suffixes(&*part, &mut head[..m], count as usize)?;
    } else {
        for (i, &name) in part.iter().enumerate() {
            head[name as usize] = i as u32;
        }
    }
    for (to, i) in part.iter_mut().zip((1..n).filter(|&i| starts(i))) {
        *to = i as u32;
    }
    for x in &mut head[..m] {
        *x = part[*x as usize];
    }
    sa[m..].fill(NONE);
    buckets(s, &mut to, true);
    for i in (0..m).rev() {
        let j = std::mem::replace(&mut sa[i], NONE);
        let at = &mut to[s[j as usize].index()];
        *at -= 1;
        sa[*at as usize] = j;
    }
    induce(s, sa, &mut to);
    Ok(())
}

// ---------- the model for the transformed text ----------

/// Most bytes repeat the last one. After three in a row, one decision says whether that goes
/// on; otherwise, the bits of the byte are predicted by what came recently (order 0, learning
/// fast), and by what follows the last byte and the last different one. A table corrects the
/// result.
const RUN: usize = 3;
struct Model {
    recent: [u16; 256],
    after: Box<[[u16; 256]; 256]>,
    /// By run length, and whether the last byte is still possible.
    fix: Box<[[[[u16; 17]; 256]; 2]; 4]>,
    run: u16,
    run_by_length: [u16; 32],
    run_by_byte: [[u16; 256]; 10],
}
#[inline(always)]
fn learn(p: &mut u16, bit: u32, rate: u32) {
    let y = if bit != 0 { 65535 } else { 0 };
    *p = (*p as i32 + ((y - *p as i32) >> rate)) as u16;
}
#[inline(always)]
fn within(p: u32) -> u32 {
    p.clamp(16, 65519)
}
fn code_bytes<const MODE: u8>(c: &mut Rc, s: &mut [u8]) {
    let fix: [u16; 17] = std::array::from_fn(|k| (k << 12).min(65535) as u16);
    let mut m = Model {
        recent: [32768; 256],
        after: boxed([32768; 256]),
        fix: boxed([[fix; 256]; 2]),
        run: 50000,
        run_by_length: [50000; 32],
        run_by_byte: [[50000; 256]; 10],
    };
    // the last byte, the one before the run, its length
    let (mut last, mut other, mut run) = (0u8, 0u8, 0usize);
    for s in s {
        let v = if MODE == DEC { 0 } else { *s };
        if run >= RUN {
            let k = match run {
                ..16 => run,
                16..32 => 16 + (run - 16) / 4,
                32..255 => 20 + run / 32,
                _ => 28,
            };
            let a = &mut m.run_by_length[k & 31];
            let b = &mut m.run_by_byte[if run < 8 { run } else { 8 + (run >= 32) as usize }][last as usize];
            let p = (5 * *a as u32 + 6 * *b as u32 + 5 * m.run as u32) >> 4;
            let bit = c.bit_m::<MODE>(within(p), (v == last) as u32);
            learn(a, bit, 7);
            learn(b, bit, 5);
            learn(&mut m.run, bit, 4);
            if bit != 0 {
                *s = last;
                run += 1;
                continue;
            }
        }
        let fix = &mut m.fix[run.min(RUN)];
        let (mut r, mut possible) = (1usize, true);
        for b in (0..8).rev() {
            let i = r & 255;
            let second = m.after[other as usize][i]; // only read
            let p1 = &mut m.after[last as usize][i];
            let p = (7 * m.recent[i] as u32 + 7 * *p1 as u32 + 2 * second as u32) >> 4;
            let f = &mut fix[possible as usize][i];
            let k = (p >> 12) as usize & 15;
            let q = f[k] as i32 + (((f[k + 1] as i32 - f[k] as i32) * (p & 4095) as i32) >> 12);
            let bit = c.bit_m::<MODE>(within((3 * q as u32 + p) >> 2), (v >> b & 1) as u32);
            learn(&mut m.recent[i], bit, 2);
            learn(p1, bit, 4);
            learn(&mut f[k], bit, 6);
            learn(&mut f[k + 1], bit, 6);
            r = r * 2 + bit as usize;
            possible = r == (last as usize | 256) >> b;
        }
        let v = r as u8;
        *s = v;
        if v == last {
            run += 1;
        } else {
            (other, last, run) = (last, v, 0);
        }
    }
}
/// Codes a section of a transformed block, with a model of its own.
pub(crate) fn bwt_code(c: &mut Rc, t: &mut [u8]) -> Res<()> {
    if c.decoding() {
        code_bytes::<DEC>(c, t);
        return c.check();
    }
    code_bytes::<ENC>(c, t);
    Ok(())
}

// ---------- blocks ----------

/// The transformed text, and the rows where the decoder starts. Rows of the sorted matrix:
/// 0 is the empty suffix. The last column has no byte in the row of the whole text, so the
/// result leaves that row out. `row[k]` is the one of the suffix at `k * part_size(n)`.
pub(crate) fn bwt_sort(s: &[u8]) -> Res<(Vec<u8>, [u32; ROWS])> {
    let (n, part) = (s.len(), part_size(s.len()));
    let mut sa = zeroed(n)?;
    sort_suffixes(s, &mut sa, 256)?;
    let (mut t, mut row) = (Vec::new(), [0; ROWS]);
    t.try_reserve_exact(n).map_err(|_| Fail::Memory)?;
    t.push(s[n - 1]);
    for (i, &at) in sa.iter().enumerate() {
        let at = at as usize;
        if at > 0 {
            t.push(s[at - 1]);
        }
        if at % STEP == 0 {
            for (k, row) in row.iter_mut().enumerate() {
                if at == k * part {
                    *row = i as u32 + 1;
                }
            }
        }
    }
    Ok((t, row))
}

/// Undoes the sorting of the segments `seg` of `t`, which hold `n` bytes, in place.
pub(crate) fn bwt_restore(threads: usize, t: &mut [u8], seg: &[u32], n: usize, row: &[u32; ROWS]) -> Res<()> {
    if row.iter().any(|&r| r < 1 || r as usize > n) {
        return Err(Fail::Corrupt);
    }
    let place = |i: u32| i as usize * SEG..((i as usize + 1) * SEG).min(t.len());
    let mut first = [0u32; 257]; // the rows that begin with a byte
    for &i in seg {
        for &b in &t[place(i)] {
            first[b as usize + 1] += 1;
        }
    }
    first[0] = 1;
    for b in 0..256 {
        first[b + 1] += first[b];
    }
    // the row of the suffix without its first byte. All entries stay within 0..=n, whatever the data
    let mut next = zeroed::<u32>(n + 1)?;
    let (mut to, mut r) = (first, 0);
    for &i in seg {
        for &b in &t[place(i)] {
            r += (r == row[0]) as u32;
            next[to[b as usize] as usize] = r;
            to[b as usize] += 1;
            r += 1;
        }
    }
    let mut shift = 0;
    while n >> shift > 65535 {
        shift += 1;
    }
    // the byte that the first of some rows begins with
    let mut b = 0;
    let hint: Vec<u8> = (0..=n >> shift)
        .map(|i| {
            while (i << shift) as u32 >= first[b + 1] {
                b += 1;
            }
            b as u8
        })
        .collect();
    // the places of each part, in pieces; the last part continues to the end
    let part = part_size(n);
    let mut parts: [Vec<&mut [u8]>; ROWS] = Default::default();
    let mut wanted = seg.iter().peekable();
    let mut done = 0;
    for (i, place) in t.chunks_mut(SEG).enumerate() {
        if wanted.next_if(|&&s| s as usize == i).is_some() {
            for piece in place.chunks_mut(STEP) {
                let k = if part > 0 { (done / part).min(ROWS - 1) } else { ROWS - 1 };
                done += piece.len();
                parts[k].push(piece);
            }
        }
    }
    // each thread does some of the parts, all of them at once
    let tasks = [1, 2, 4, 8].into_iter().rfind(|&t| t <= threads).unwrap_or(1);
    let mut parts = parts.into_iter();
    let work: Vec<Mutex<Vec<Vec<&mut [u8]>>>> = (0..tasks).map(|_| Mutex::new(parts.by_ref().take(ROWS / tasks).collect())).collect();
    let step = |at: &mut u32, to: &mut u8| {
        let a = *at as usize;
        let mut b = hint[a >> shift] as usize;
        while *at >= first[b + 1] {
            b += 1;
        }
        *to = b as u8;
        *at = next[a];
    };
    parallel(threads, tasks, |task| {
        let mut parts = lock(&work[task]);
        let count = parts.len();
        let mut at = [0; ROWS];
        at[..count].copy_from_slice(&row[task * count..][..count]);
        for i in 0..part / STEP {
            let mut to: [&mut [u8]; ROWS] = Default::default();
            for (to, part) in to.iter_mut().zip(parts.iter_mut()) {
                *to = &mut *part[i];
            }
            for j in 0..STEP {
                for (at, to) in at[..count].iter_mut().zip(&mut to) {
                    step(at, &mut to[j]);
                }
            }
        }
        if let Some(rest) = parts.last_mut() {
            for to in rest.iter_mut().skip(part / STEP).flat_map(|p| p.iter_mut()) {
                step(&mut at[count - 1], to);
            }
        }
    });
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn roundtrip(s: &[u8]) {
        let (mut t, row) = bwt_sort(s).unwrap();
        // the suffixes in order, the slow way
        if s.len() < 3000 {
            let mut all: Vec<usize> = (0..=s.len()).collect();
            all.sort_by(|&a, &b| s[a..].cmp(&s[b..]));
            let want: Vec<u8> = all.iter().filter(|&&i| i > 0).map(|&i| s[i - 1]).collect();
            assert!(t == want);
        }
        let mut c = Rc::encoder();
        bwt_code(&mut c, &mut t).unwrap();
        let out = c.finish();
        for threads in [1, 3, 8] {
            let mut u = vec![0; s.len()];
            bwt_code(&mut Rc::decoder(&out), &mut u).unwrap();
            assert!(u == t);
            let seg: Vec<u32> = (0..s.len().div_ceil(SEG) as u32).collect();
            bwt_restore(threads, &mut u, &seg, s.len(), &row).unwrap();
            assert!(u == s);
        }
    }
    #[test]
    fn blocks() {
        let mut x = 1u32;
        let mut random = |n: u32| {
            x = x.wrapping_mul(1103515245).wrapping_add(12345);
            (x >> 16) % n
        };
        for n in [1, 2, 3, 10, 1000, 2999, 40000, 150001] {
            for kind in 0..5 {
                let s: Vec<u8> = (0..n)
                    .map(|i| match kind {
                        0 => 7,
                        1 => (i % 3) as u8,
                        2 => random(2) as u8,
                        3 => random(256) as u8,
                        _ => b"abracadabra, simsalabim"[(i % 23) as usize] ^ (random(40) == 0) as u8,
                    })
                    .collect();
                roundtrip(&s);
            }
        }
    }
}
