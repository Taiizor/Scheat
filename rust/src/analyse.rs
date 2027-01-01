//! Per-segment analysis: text, records, pixels, sound or incompressible?
//! Decides how each 32 KB segment is modelled. Encoder only.

use crate::bwt::*;
use crate::common::*;
use crate::lz::*;
use crate::media::*;
use crate::mix::*;
use crate::sampled::*;
use crate::thread::*;

/// Segments analysed by one job.
const CHUNK: usize = 32;
const LT_BITS: u32 = 18;
const RECORD_MAX: usize = 1024;
const COST_MAX: u64 = !0 >> 8;

pub(crate) struct Analysis<'a> {
    pub(crate) s: &'a [u8],
    pub(crate) hints: &'a Hints,
    /// The general coder is the context mixer (levels 6-9).
    pub(crate) mixing: bool,
    /// Look for unannounced audio and images.
    pub(crate) signals: bool,
}

/// log2(v) with 16 fraction bits, interpolated linearly.
fn lg(v: u64) -> u32 {
    let n = 63 - (v | 1).leading_zeros();
    n * 65536 + (if n > 16 { v >> (n - 16) } else { v << (16 - n) }) as u32 - 65536
}
/// Cost of the segment with a plain order-0 model.
fn order0_cost(s: &[u8]) -> u64 {
    let mut c = [0u32; 256];
    for &x in s {
        c[x as usize] += 1;
    }
    let all = lg(s.len() as u64);
    c.iter().filter(|&&c| c != 0).map(|&c| c as u64 * (all - lg(c as u64)) as u64).sum()
}

/// A miniature of the mixing model: orders 1-3.
struct Light {
    t: [Box<[u16; 1 << LT_BITS]>; 3],
    w: [i32; 3],
    /// The cost of every byte in the last segment.
    each: Vec<u32>,
}
impl Light {
    fn new() -> Light {
        Light { t: [boxed(32768), boxed(32768), boxed(32768)], w: [26214; 3], each: Vec::with_capacity(SEG) }
    }
    fn cost(&mut self, s: &[u8], a: usize, end: usize) -> u64 {
        const MASK: u32 = (1 << LT_BITS) - 1;
        let mut cost = 0;
        self.each.clear();
        for pos in a..end {
            let before: u64 = cost;
            let c = last8(s, pos) as u32;
            let h1 = (c & 255) << 8;
            let h2 = (c & 0xffff).wrapping_mul(0x9E37_79B1) >> (32 - LT_BITS);
            let h3 = ((c & 0xff_ffff) + 1).wrapping_mul(0x85EB_CA6B) >> (32 - LT_BITS);
            let mut c0 = 1u32;
            for b in (0..8).rev() {
                let bit = s[pos] as u32 >> b & 1;
                let m = c0 * 0x9E35;
                let at = [h1 | c0, h2 ^ m, h3 ^ m].map(|h| (h & MASK) as usize);
                let mut x = [0i32; 3];
                let mut d = 0i32;
                for i in 0..3 {
                    x[i] = stretch16(self.t[i][at[i]]);
                    d = d.wrapping_add(self.w[i].wrapping_mul(x[i]) >> 10);
                }
                let (p, y) = (squash14(d), if bit != 0 { 65535 } else { 0 });
                cost += bit_cost(p.max(1) as u32, bit) as u64;
                let e = (y - p) * 197 >> 10;
                for i in 0..3 {
                    self.w[i] = self.w[i].wrapping_add((x[i] * e + 8192) >> 14);
                    let q = &mut self.t[i][at[i]];
                    *q = (*q as i32 + ((y - *q as i32) >> 4)) as u16;
                }
                c0 = c0 * 2 + bit;
            }
            self.each.push((cost - before) as u32);
        }
        cost
    }
    /// The part of that cost that a dictionary saves: what repeats something not far back.
    /// Tables do that, signals never.
    fn repeated(&self, s: &[u8], a: usize, end: usize) -> u64 {
        const WINDOW: usize = 1 << 18;
        const LEN: usize = 16;
        const TOKEN: u64 = 24 << 16;
        let from = a.saturating_sub(WINDOW);
        let mut last = vec![0u32; 1 << 16];
        let (mut sum, mut done) = (0, a);
        for (i, p) in (from..).zip(s[from..end].windows(LEN)) {
            let h = le32(p, 0).wrapping_mul(0x9E37_79B1)
                ^ le32(p, 4).wrapping_mul(0x85EB_CA6B)
                ^ le32(p, 8).wrapping_mul(0xC2B2_AE35)
                ^ le32(p, 12).wrapping_mul(0x27D4_EB2F);
            let last = &mut last[(h >> 16) as usize];
            if i >= a && *last != 0 && s[from + *last as usize - 1..][..LEN] == *p {
                let mut t: u64 = self.each[i.max(done) - a..i + LEN - a].iter().map(|&x| x as u64).sum();
                if i > done || done == a {
                    t = t.saturating_sub(TOKEN);
                }
                sum += t;
                done = i + LEN;
            }
            *last = (i - from) as u32 + 1;
        }
        sum
    }
}

/// 16-bit samples: roughly how many bits do the differences between neighbours need?
fn diff_cost(s: &[u8], step: usize) -> u64 {
    let sample = |p: usize| le16(s, p) as i16 as i32;
    let (mut sum, mut n) = (0u64, 0u64);
    for p in (step..s.len().saturating_sub(1)).step_by(2) {
        sum += sample(p).abs_diff(sample(p - step)) as u64;
        n += 1;
    }
    (sum * 256).checked_div(n).map_or(COST_MAX, |v| (lg(v + 128) - 6 * 65536) as u64 * n)
}
/// 16-bit images: how many samples back does the data resemble itself most?
fn row_width(s: &[u8], a: usize, end: usize, prev: u32) -> u32 {
    const N: usize = 4096;
    let t0 = if a >= 2 * SIG_WMAX { a } else { a + 2 * SIG_WMAX };
    if t0 + 2 * N > end {
        return 0;
    }
    let x: Vec<i16> = s[t0 - 2 * SIG_WMAX..t0 + 2 * N].chunks_exact(2).map(|p| i16::from_le_bytes([p[0], p[1]])).collect();
    let (mut sum, mut best, mut dp, mut w) = (0u64, u32::MAX, u32::MAX, 0);
    for k in 32..=SIG_WMAX {
        let (p, q) = (&x[SIG_WMAX..SIG_WMAX + N], &x[SIG_WMAX - k..SIG_WMAX - k + N]);
        let d: u32 = p.iter().zip(q).map(|(&p, &q)| (p as i32 - q as i32).unsigned_abs()).sum();
        sum += d as u64;
        if k as u32 == prev {
            dp = d;
        }
        if d < best {
            best = d;
            w = k as u32;
        }
    }
    if best as u64 * 10 > sum / (SIG_WMAX as u64 - 31) * 7 {
        return 0;
    }
    if prev != 0 && dp <= best + best / 5 { prev } else { w } // change the width only for a reason
}
/// Text (0), binary (1), or records: at which distance do bytes repeat most often?
fn layout(s: &[u8]) -> u32 {
    let n = s.len();
    let txt = s.iter().filter(|&&x| (32..127).contains(&x) || x == 10 || x == 13 || x == 9 || x >= 0xC2).count();
    if txt * 100 >= n * 90 {
        return 0;
    }
    if n < 4 * RECORD_MAX {
        return 1;
    }
    let mut cnt = [0u32; RECORD_MAX + 1];
    let (mut best, mut rb, mut sum) = (0u32, 0, 0u64);
    let p = &s[RECORD_MAX..];
    for r in 3..=RECORD_MAX {
        let q = &s[RECORD_MAX - r..n - r];
        // 128 comparisons at a time fit into bytes
        let c = p.chunks(128).zip(q.chunks(128)).map(|(p, q)| p.iter().zip(q).map(|(p, q)| (p == q) as u8).sum::<u8>() as u32).sum();
        cnt[r] = c;
        sum += c as u64;
        if c > best {
            best = c;
            rb = r;
        }
    }
    let (avg, best) = (sum / (RECORD_MAX as u64 - 2), best as u64);
    if best * 2 < avg * 5 || best * 20 < avg * 20 + n as u64 {
        return 1;
    }
    // the record itself, not a multiple
    (3..rb).find(|&r| rb % r == 0 && cnt[r] as u64 * 5 > avg + 4 * best).unwrap_or(rb) as u32
}

/// Tries signal models on the segments of one job.
struct Trial<'a> {
    s: &'a [u8],
    /// Start of the first segment, and a copy of everything from there on: the signal
    /// coder wants to be able to write, although it does not when it runs dry.
    base: usize,
    copy: Vec<u8>,
    /// Mono, stereo, image.
    g: [Sig; 3],
}
impl Trial<'_> {
    fn cost(&mut self, g: usize, a: usize, end: usize, kind: u8, par: u32, cont: bool) -> Res<u64> {
        let b = self.base;
        if self.copy.len() < end - b {
            self.copy.extend_from_slice(&self.s[b + self.copy.len()..end]);
        }
        let mut c = Rc::dry();
        self.g[g].code(&mut c, &mut self.copy, a - b, end - b, kind, par, cont)?;
        Ok(c.cost)
    }
}

/// Kind and parameter of the segments of job `j`.
fn analyse_chunk(x: &Analysis, j: usize) -> Res<Vec<(u8, u32)>> {
    let (s, i0) = (x.s, j * CHUNK);
    let i1 = (i0 + CHUNK).min(s.len().div_ceil(SEG));
    let mut trial = Trial { s, base: i0 * SEG, copy: Vec::new(), g: [Sig::new(), Sig::new(), Sig::new()] };
    let mut light = None;
    let mut width = 0;
    let mut out = Vec::with_capacity(CHUNK);
    for i in i0..i1 {
        let a = i * SEG;
        let end = (a + SEG).min(s.len());
        let seg = &s[a..end];
        let raw = (seg.len() as u64) << 19;
        let (mut kind, mut par) = (SEG_GEN, 0);
        let hint = x.hints.at(a, end);
        if let Some(h) = hint.filter(|h| h.kind == SEG_GEN || h.kind == SEG_PIX8) {
            out.push(match (x.mixing, h.kind) {
                (true, _) => (SEG_GEN, h.par),
                (_, SEG_PIX8) => (SEG_PIX8, h.par),
                _ => (SEG_GEN, 0),
            });
            continue;
        }
        let h0 = order0_cost(seg);
        let (d0, d1, d2) = (diff_cost(seg, 2), diff_cost(&seg[1..], 2), diff_cost(seg, 4));
        let sound = hint.is_some() || (x.signals && d0.min(d1).min(d2) < h0 - h0 / 16);
        let noise = h0 > raw - raw / 64;
        if sound || noise {
            let light = light.get_or_insert_with(|| {
                let mut l = Light::new();
                if i > 0 {
                    l.cost(s, a - SEG, a); // warm up on the previous segment
                }
                l
            });
            let mut lc = light.cost(s, a, end);
            let mut best = COST_MAX;
            if let Some(h) = hint {
                let frame = frame_bytes(h.kind, h.par) as usize;
                let ph = if h.a > a { h.a - a } else { frame - (a - h.a) % frame } % frame;
                kind = h.kind;
                par = h.par & (sig_phase(1) - 1) | sig_phase(ph as u32);
                best = trial.cost(0, a, end, kind, par, false)?;
            } else if sound {
                let ph = if d1 < d0 && d1 < d2 { sig_phase(1) } else { 0 };
                let mono = trial.cost(0, a, end, SEG_MONO, ph, false)?;
                let stereo = trial.cost(1, a, end, SEG_STEREO, ph, false)?;
                let w = if ph != 0 { 0 } else { row_width(s, a, end, width) };
                let img = if w != 0 { trial.cost(2, a, end, SEG_MONO, w, i > i0 && w == width)? } else { COST_MAX };
                (best, kind, par) = (mono, SEG_MONO, ph);
                if img < best - best / 200 {
                    (best, par, width) = (img, w, w);
                }
                if stereo < best - best / 200 {
                    (best, kind, par) = (stereo, SEG_STEREO, ph);
                }
            }
            if hint.is_none() && best < lc - lc / 32 {
                let t = light.repeated(s, a, end);
                if t > raw / 8 {
                    lc -= t; // less: the plain background of a picture
                }
            }
            if !(best < lc - lc / 32 && best < raw - raw / 100) {
                par = 0;
                kind = if lc > raw - raw / 500 { SEG_RAW } else { SEG_GEN };
            }
        }
        if kind == SEG_GEN {
            par = if x.mixing { layout(seg) } else { 0 };
        }
        out.push((kind, par));
    }
    Ok(out)
}

/// Kind and parameter of every segment.
pub(crate) fn analyse(threads: usize, x: &Analysis) -> Res<(Vec<u8>, Vec<u32>)> {
    let nseg = x.s.len().div_ceil(SEG);
    let (mut kind, mut par) = (Vec::with_capacity(nseg), Vec::with_capacity(nseg));
    for part in parallel_map(threads, nseg.div_ceil(CHUNK), |j| analyse_chunk(x, j)) {
        for (k, p) in part? {
            kind.push(k);
            par.push(p);
        }
    }
    if !x.mixing {
        return Ok((kind, par));
    }
    // a record length is only credible if most neighbouring segments agree
    let p = par.clone();
    for i in 0..nseg {
        let end = ((i + 1) * SEG).min(x.s.len());
        if kind[i] != SEG_GEN || !(2..=RECORD_MAX as u32).contains(&p[i]) || x.hints.at(i * SEG, end).is_some() {
            continue;
        }
        let (mut same, mut all) = (0, 0);
        for k in i.saturating_sub(4)..(i + 5).min(nseg) {
            if kind[k] == SEG_GEN && p[k] != 0 && p[k] < PAR_CODE {
                all += 1;
                same += (p[k] == p[i]) as usize;
            }
        }
        if same * 2 <= all {
            par[i] = 1;
        }
    }
    Ok((kind, par))
}

// ---------- sorted text ----------

/// Segments: with less, the mixer needs less space.
const TEXT_MIN: usize = 64;
/// Segments.
const TRIAL: usize = 8;

/// Sorting codes prose and databases ten times as fast as the mixer, and as well if there is
/// enough of them; program sources, tables and markup need up to a third more space with it.
/// So each megabyte is first compared with what the fastest level makes of it, which rules out
/// programs. Then a piece is coded with both; similar neighbours share the answer.
/// `full`, `tab_bits`: the model they are compared with.
pub(crate) fn find_text(threads: usize, s: &[u8], kind: &mut [u8], par: &mut [u32], full: usize, tab_bits: u32) -> Res<()> {
    let seg: Vec<usize> = (0..kind.len()).filter(|&i| kind[i] == SEG_GEN && par[i] <= RECORD_MAX as u32).collect();
    if seg.len() < TEXT_MIN {
        return Ok(());
    }
    // the middle of a chunk; its size when sorted
    let middle = |j: usize, n: usize| {
        let chunk = &seg[j * CHUNK..seg.len().min((j + 1) * CHUNK)];
        &chunk[(chunk.len() - n) / 2..][..n]
    };
    let gather = |seg: &[usize]| seg.iter().flat_map(|i| s[i * SEG..].iter().take(SEG)).copied().collect::<Vec<u8>>();
    let sorted_size = |s: &[u8]| {
        let (mut t, _) = bwt_sort(s)?;
        let mut c = Rc::encoder();
        bwt_code(&mut c, &mut t)?;
        Ok(c.finish().len())
    };
    // 1. compared with level 1: bytes, and percent
    let chunks = seg.len().div_ceil(CHUNK);
    let whole = |j: usize| seg.len() - j * CHUNK >= TRIAL;
    let first = parallel_map(threads, chunks, |j| {
        if !whole(j) {
            return Ok((0, 0)); // the rest at the end
        }
        let s = gather(middle(j, TRIAL / 2));
        let size = sorted_size(&s)?;
        let mut c = Rc::encoder();
        lz_encode(&mut c, &s, 1);
        Ok((size, size * 100 / (c.finish().len() + 1)))
    });
    let first = first.into_iter().collect::<Res<Vec<(usize, usize)>>>()?;
    // 2. who is tested instead of whom?
    let mut like: Vec<Option<usize>> = Vec::with_capacity(chunks);
    let mut last: Option<usize> = None;
    for (j, &(size, ratio)) in first.iter().enumerate() {
        if !whole(j) {
            like.push(like.last().copied().flatten());
            break;
        }
        if ratio > 92 {
            like.push(None);
            continue;
        }
        let near = last.filter(|&l| {
            let (size0, ratio0) = first[l];
            ratio <= ratio0 + 5 && ratio0 <= ratio + 5 && size <= size0 / 4 * 5 && size0 <= size / 4 * 5
        });
        if near.is_none() {
            last = Some(j);
        }
        like.push(last);
    }
    // 3. compared with the mixer
    let yes = parallel_map(threads, chunks, |j| {
        if like[j] != Some(j) {
            return Ok(false);
        }
        let seg = middle(j, TRIAL);
        let mut s = gather(seg);
        let size = sorted_size(&s)?;
        let (mut m, mut c) = (Mix::new(s.len(), full, tab_bits, true)?, Rc::encoder());
        for (k, &i) in seg.iter().enumerate() {
            let end = ((k + 1) * SEG).min(s.len());
            m.code(&mut c, &mut s, k * SEG, end, par[i])?;
        }
        Ok(size * 100 <= c.finish().len() * 110)
    });
    let yes = yes.into_iter().collect::<Res<Vec<bool>>>()?;
    let text: Vec<usize> = (0..seg.len()).filter(|i| like[i / CHUNK].is_some_and(|l| yes[l])).map(|i| seg[i]).collect();
    if text.len() >= TEXT_MIN {
        for i in text {
            (kind[i], par[i]) = (SEG_TEXT, 0);
        }
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn logarithm() {
        assert_eq!((lg(1), lg(2), lg(3), lg(1 << 40)), (0, 65536, 98304, 40 << 16));
    }

    #[test]
    fn layouts() {
        let text: Vec<u8> = b"All human beings are born free and equal. ".iter().cycle().take(SEG).copied().collect();
        assert_eq!(layout(&text), 0);
        let noise: Vec<u8> = (0..SEG as u32).map(|i| (i.wrapping_mul(i) >> 7) as u8).collect();
        assert_eq!(layout(&noise[..100]), 1);
        let records: Vec<u8> = (0..SEG).map(|i| if i % 28 < 20 { (i % 28) as u8 * 3 } else { noise[i] }).collect();
        assert_eq!(layout(&records), 28);
    }
}
