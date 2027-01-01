//! Context mixing: many small models predict each bit, a gated linear network
//! weighs them, an arithmetic coder turns the result into output. Follows the
//! ideas of Matt Mahoney's PAQ family. (`mix.c`, `mix_code.inc`)
//!
//! Parameter of a segment: 0 text, 1 binary, 2..=16383 records of that many
//! bytes, [`pix_par`] for 8-bit pixels, or [`PAR_X86`] and [`PAR_ARM64`] for machine code
//! without its addresses.

use crate::code::{Arm, X86};
use crate::common::*;
use crate::media::{PAR_ARM64, PAR_CODE, PAR_X86};
use crate::rls::*;

const MIX_CTX: usize = 14;
const MIX_IN: usize = 32;
const MATCH_MIN: i32 = 6;
const APM_BINS: usize = 25;
/// Size of the C library's model structure without the hash tables. The memory
/// figure in the frame header is computed from it, so it is part of the format.
const MIX_STRUCT: u64 = 14_445_920;
/// What skipping needs in addition.
const SURE_STRUCT: u64 = 394_656;

/// Statistics of one bit in one context, packed: bits 0-15 P(1), bits 16-23 the last
/// seven bits seen (behind a leading 1), bits 24-31 how often it was seen.
type Slot = u32;
const SLOT_NEW: Slot = 1 << 16 | 32768;
/// Words in a bucket: a 16-bit check value, then a binary tree of 4 bits (15 slots).
const BUCKET: usize = 16;

/// The hash table of all contexts, aligned to cache lines.
struct Table {
    v: Vec<u32>,
    off: usize,
    len: usize,
}
impl Table {
    fn new(len: usize) -> Res<Table> {
        let v = zeroed::<u32>(len + BUCKET)?;
        let off = (v.as_ptr() as usize).wrapping_neg() % 64 / 4;
        Ok(Table { v, off, len })
    }
    fn get(&self) -> &[u32] {
        &self.v[self.off..self.off + self.len]
    }
    fn get_mut(&mut self) -> &mut [u32] {
        &mut self.v[self.off..self.off + self.len]
    }
}

/// Mixer weights with 16 fraction bits, at most 8.0 = 2^19. A weight is `hi * 4096 + lo / 2`
/// with an even `lo` in 0..=8190: this way all products fit into the 16-bit lanes that
/// every SIMD unit multiplies quickly. [`dot`] and [`train`] state the plain formulas.
#[derive(Clone, Copy, Debug, PartialEq)]
#[repr(align(64))]
struct Weights {
    hi: [i16; MIX_IN],
    lo: [i16; MIX_IN],
}

pub(crate) struct Mix {
    /// Mixer weights, selected by different aspects of the context.
    w_c0: Box<[[Weights; 256]; 4]>,
    w_c1: Box<[Weights; 2048]>,
    w_col: Box<[Weights; 2048]>,
    w_pix: Box<[Weights; 2048]>,
    w_state: Box<[[Weights; 256]; 4]>,
    w_final: Box<[[[i32; 4]; 1024]; 4]>,
    /// 22-bit probabilities.
    apm1: Box<[[i32; APM_BINS]; 65536]>,
    apm2: Box<[[i32; APM_BINS]; 65536]>,
    order0: [Slot; 256],
    ir: [Rls; 4],
    ierr: Box<[u16; PIX_ERR]>,
    /// By mode, context, history and class of the count: P(1).
    ind: Box<[[[u16; 1024]; MIX_CTX + 1]; 4]>,
    mm_p: [u16; 64],
    tab: Table,
    mm: Vec<u32>,
    line: usize,
    line2: usize,
    mptr: usize,
    /// Buckets per context - 1.
    tab_mask: u32,
    word: u32,
    prev: u32,
    prev2: u32,
    seen: u32,
    mm_shift: u32,
    mlen: i32,
    full: usize,
    /// Bytes that are almost certain are coded with one decision (since 1.5).
    skip: bool,
    sure: Sure,
    /// The last eight guesses of the match; 0: there is none.
    mhist: u32,
}

/// Is the next byte the one after the last match? Answered before the contexts are looked at,
/// and if the answer is almost certain, this one decision replaces the eight for the bits.
#[derive(Clone)]
struct Sure {
    /// Length of the match, the last four guesses.
    by_length: [[u16; 16]; 30],
    /// The byte, and what comes before it.
    by_last: Box<[u16; 65536]>,
    by_four: Box<[u16; 65536]>,
    by_word: Box<[u16; 65536]>,
    w: [[i32; 4]; 30],
}
/// Of 65536: from here on, the one decision is taken...
const SURE: i32 = 65000;
/// ... and below this, not even considered.
const SURE_GATE: i32 = 52000;
/// An estimate, and what it is made of.
#[derive(Default)]
struct Guess {
    p: i32,
    /// Below the gate: only the first probability counts.
    small: bool,
    length: (usize, usize),
    at: [usize; 3],
    x: [i32; 4],
}
impl Sure {
    fn new() -> Sure {
        let by_length = std::array::from_fn(|i| [if i < 8 { 50000 } else { 62000 }; 16]);
        Sure { by_length, by_last: boxed(57000), by_four: boxed(57000), by_word: boxed(57000), w: [[20000; 4]; 30] }
    }
    #[inline(always)]
    fn guess(&self, len: i32, hist: u32, c4: u32, word: u32, ch: u32) -> Guess {
        let k = match len {
            ..16 => len,
            16..32 => 16 + (len - 16) / 4,
            32..256 => 20 + len / 32,
            256..1024 => 28,
            _ => 29,
        } as usize;
        let length = (k.min(29), hist as usize & 15);
        let first = self.by_length[length.0][length.1];
        if (first as i32) < SURE_GATE {
            return Guess { p: 1, small: true, length, ..Guess::default() };
        }
        let key = m(ch + 256, M1);
        let at = [((c4 & 255) << 8 | ch) as usize, ((m(c4, GOLD) ^ key) >> 16) as usize, ((m(word.wrapping_add(c4 & 255), 0x85EB_CA6B) ^ key) >> 16) as usize];
        let x = [first, self.by_last[at[0] & 0xffff], self.by_four[at[1] & 0xffff], self.by_word[at[2] & 0xffff]].map(stretch16);
        let d: i32 = x.iter().zip(&self.w[length.0]).map(|(x, w)| x * w).sum();
        Guess { p: squash14(d >> 10).clamp(1, 65520), small: false, length, at, x }
    }
    #[inline(always)]
    fn learn(&mut self, g: &Guess, yes: bool) {
        let y = if yes { 65535 } else { 0 };
        let move_to = |p: &mut u16, rate: i32| *p = (*p as i32 + ((y - *p as i32) >> rate)) as u16;
        move_to(&mut self.by_length[g.length.0][g.length.1], 6);
        if g.small {
            return;
        }
        let e = ((y - g.p) * 12) >> 10;
        for (w, x) in self.w[g.length.0].iter_mut().zip(&g.x) {
            *w = (*w + ((x * e + 8192) >> 14)).clamp(-(1 << 17), 1 << 17);
        }
        move_to(&mut self.by_last[g.at[0] & 0xffff], 5);
        move_to(&mut self.by_four[g.at[1] & 0xffff], 5);
        move_to(&mut self.by_word[g.at[2] & 0xffff], 5);
    }
}

/// Everything that depends on the count `n` of a slot: bits 0-15 adaptation rate, bits
/// 16-18 confidence (0..=4), bits 24-25 class of the count, bit 27: n < 255, bit 31: n > 0.
static COUNT: [u32; 256] = {
    let mut t = [0; 256];
    let mut n = 0;
    while n < 256 {
        let r = 655360 / (10 * n as u32 + 16); // 65536 / (n + 1.6)
        let rate = if r < 409 { 409 } else { r };
        let confidence = if n > 3 { 4 } else { n as u32 };
        let class = (n >= 8) as u32 + (n >= 16) as u32 + (n >= 40) as u32;
        t[n] = rate | confidence << 16 | class << 24 | ((n < 255) as u32) << 27 | ((n > 0) as u32) << 31;
        n += 1;
    }
    t
};
#[inline(always)]
fn count_info(s: Slot) -> u32 {
    COUNT[(s >> 24) as usize]
}
#[inline(always)]
fn confidence(info: u32) -> i32 {
    (info >> 16 & 7) as i32
}
/// All ones if n > 0, else 0. Whether a context is new is hard to predict: better compute
/// too much than branch.
#[inline(always)]
fn known_mask(info: u32) -> i32 {
    info as i32 >> 31
}
/// Index into the indirect statistics: history and class of the count.
#[inline(always)]
fn ind_index(s: Slot, info: u32) -> usize {
    ((s >> 14 & 0x3fc | info >> 24 & 3) & 1023) as usize
}

/// 8 * stretch(p): the form in which the mixer takes its inputs.
static STRETCH8: [i16; 4096] = {
    let mut t = [0; 4096];
    let mut i = 0;
    while i < 4096 {
        t[i] = STRETCH[i] * 8;
        i += 1;
    }
    t
};
#[inline(always)]
fn input(p16: u16) -> i16 {
    STRETCH8[(p16 >> 4) as usize]
}
/// 8 * (stretch(p) * confidence >> 2)
#[inline(always)]
fn weak_input(p16: u16, confidence: i32) -> i16 {
    ((input(p16) as i32 * confidence) >> 2) as i16 & !7
}

const fn contexts(full: usize) -> usize {
    match full {
        2 => 14,
        1 => 10,
        _ => 6,
    }
}
fn table_buckets(bytes: usize, tab_bits: u32) -> usize {
    let mut n = 1 << 10;
    while n < bytes / 2 && n < 1 << tab_bits {
        n *= 2;
    }
    n
}
fn match_bits(bytes: usize) -> u32 {
    let mut b = 12;
    while b < 22 && 1u64 << b < 2 * bytes as u64 {
        b += 1;
    }
    b
}
/// Memory of one model, as stated in the frame header.
pub(crate) fn mix_memory(bytes: usize, full: usize, tab_bits: u32, skip: bool) -> u64 {
    MIX_STRUCT + if skip { SURE_STRUCT } else { 0 } + table_buckets(bytes, tab_bits) as u64 * 64 * contexts(full) as u64 + (4 << match_bits(bytes))
}

impl Mix {
    /// `bytes`: total input the model will see; `full`: context set, 0 (light), 1 or 2 (maximum);
    /// `skip`: see [`Sure`].
    pub(crate) fn new(bytes: usize, full: usize, tab_bits: u32, skip: bool) -> Res<Mix> {
        let n = table_buckets(bytes, tab_bits);
        let mb = match_bits(bytes);
        let mut hist = [0u16; 1024];
        for (h, v) in hist.chunks_exact_mut(4).enumerate() {
            // start: share of ones in the history
            let (mut len, mut ones) = (0, 0);
            while h >> (len + 1) != 0 {
                ones += h >> len & 1;
                len += 1;
            }
            v.fill((65535 * (10 * ones + 4) / (10 * len + 8)) as u16);
        }
        let mut w = Weights::new(match full {
            2 => 7864,
            1 => 9830,
            _ => 13107,
        });
        let bias = lanes(full) - 1;
        (w.hi[bias], w.lo[bias]) = (0, 0);
        let f = if full != 0 { 21845 } else { 32768 };
        let apm: Box<[[i32; APM_BINS]; 65536]> = boxed(std::array::from_fn(|j| squash14((j as i32 - 12) * 16384) << 6));
        Ok(Mix {
            w_c0: boxed([w; 256]),
            w_c1: boxed(w),
            w_col: boxed(w),
            w_pix: boxed(w),
            w_state: boxed([w; 256]),
            w_final: boxed([[f, f, f, 0]; 1024]),
            apm2: apm.clone(),
            apm1: apm,
            order0: [SLOT_NEW; 256],
            ir: [Rls::EMPTY; 4],
            ierr: boxed(0),
            ind: boxed([hist; MIX_CTX + 1]),
            mm_p: std::array::from_fn(|i| if skip && i > 40 { 50000 } else { (65535 - 20000 / (i + 1)) as u16 }),
            tab: Table::new(n * BUCKET * contexts(full))?,
            mm: zeroed(1 << mb)?,
            line: 0,
            line2: 0,
            mptr: 0,
            tab_mask: n as u32 - 1,
            word: 0,
            prev: 0,
            prev2: 0,
            seen: 0,
            mm_shift: 64 - mb,
            mlen: 0,
            full,
            skip,
            sure: Sure::new(),
            mhist: 0,
        })
    }

    pub(crate) fn try_clone(&self) -> Res<Mix> {
        let mut tab = Table::new(self.tab.len)?;
        tab.get_mut().copy_from_slice(self.tab.get());
        let mut mm = zeroed(self.mm.len())?;
        mm.copy_from_slice(&self.mm);
        Ok(Mix {
            w_c0: self.w_c0.clone(),
            w_c1: self.w_c1.clone(),
            w_col: self.w_col.clone(),
            w_pix: self.w_pix.clone(),
            w_state: self.w_state.clone(),
            w_final: self.w_final.clone(),
            apm1: self.apm1.clone(),
            apm2: self.apm2.clone(),
            order0: self.order0,
            ir: self.ir.clone(),
            ierr: self.ierr.clone(),
            ind: self.ind.clone(),
            mm_p: self.mm_p,
            tab,
            mm,
            sure: self.sure.clone(),
            ..*self
        })
    }

    /// Codes `s[a..end]`, one stretch with the same parameter. `s[..a]` is the history.
    pub(crate) fn code(&mut self, c: &mut Rc, s: &mut [u8], a: usize, end: usize, par: u32) -> Res<()> {
        match (self.full, c.decoding()) {
            (0, false) => mix_code::<0, 6, 16, false>(self, c, s, a, end, par),
            (0, true) => mix_code::<0, 6, 16, true>(self, c, s, a, end, par),
            (1, false) if par == 0 => mix_code::<1, 9, 24, false>(self, c, s, a, end, par),
            (1, true) if par == 0 => mix_code::<1, 9, 24, true>(self, c, s, a, end, par),
            (1, false) => mix_code::<1, 10, 24, false>(self, c, s, a, end, par),
            (1, true) => mix_code::<1, 10, 24, true>(self, c, s, a, end, par),
            (_, false) => mix_code::<2, 14, 32, false>(self, c, s, a, end, par),
            (_, true) => mix_code::<2, 14, 32, true>(self, c, s, a, end, par),
        }
    }
}

// ---------- the mixer: hot loops ----------

/// Mixer inputs: twice the contexts, order 0 (2), match, bias, rounded up.
const fn lanes(full: usize) -> usize {
    match full {
        2 => 32,
        1 => 24,
        _ => 16,
    }
}

impl Weights {
    fn new(v: i32) -> Weights {
        Weights { hi: [(v >> 12) as i16; MIX_IN], lo: [(v & 4095) as i16 * 2; MIX_IN] }
    }
}

/// Eight lanes, one SIMD register. The compiler turns every operation on it into one
/// instruction, as long as it does not see too much at once: see [`dot`].
type Lanes = [i16; 8];
#[inline(always)]
fn load(a: &[i16], c: usize) -> Lanes {
    let Ok(v) = a[c * 8..c * 8 + 8].try_into() else { unreachable!() };
    v
}
#[inline(always)]
fn save(a: &mut [i16], c: usize, v: Lanes) {
    a[c * 8..c * 8 + 8].copy_from_slice(&v);
}
#[inline(always)]
fn zip(a: Lanes, b: Lanes, f: impl Fn(i16, i16) -> i16) -> Lanes {
    std::array::from_fn(|k| f(a[k], b[k]))
}
/// `a * b >> 16`
#[inline(always)]
fn mul_high(a: Lanes, b: Lanes) -> Lanes {
    zip(a, b, |a, b| ((a as i32 * b as i32) >> 16) as i16)
}

/// `sum(w[i] * x[i] >> 10)`, rounding every product down. `x8`: all x times 8, |x| <= 2307.
///
/// Not inlined, like [`train`]: on its own this loop is vectorised reliably, inside the
/// big loop or together with a second one the optimizer mixes everything up.
#[inline(never)]
fn dot<const N: usize>(w: &Weights, x8: &[i16; N]) -> i32 {
    // w * x >> 10 = hi * x8 / 2 + (lo * 4 * x8 >> 16)
    let (mut sum, mut low) = (0i32, [0i16; 8]);
    for c in 0..N / 8 {
        let (h, x) = (load(&w.hi, c), load(x8, c));
        let pairs: [i32; 4] = std::array::from_fn(|k| h[2 * k] as i32 * x[2 * k] as i32 + h[2 * k + 1] as i32 * x[2 * k + 1] as i32);
        sum += pairs.iter().sum::<i32>() >> 1;
        low = zip(low, mul_high(load(&w.lo, c).map(|v| v << 2), x), |a, b| a + b);
        // three of these fit into 16 bits
        if c % 3 == 2 || c == N / 8 - 1 {
            // the black box keeps the optimizer from widening the products to 32 bits
            sum += std::hint::black_box(low).iter().map(|&v| v as i32).sum::<i32>();
            low = [0; 8];
        }
    }
    sum
}

/// `w[i] = clamp(w[i] + (x[i] * e + 8192 >> 14))` for every set of weights; |e| <= 109054.
#[inline(always)]
fn train<const N: usize, const S: usize>(w: [&mut Weights; S], x8: &[i16; N], e: [i32; S]) {
    // one decision for all: the errors are similar, and wrong guesses of the processor cost more
    let size = e.iter().fold(0, |a, e| a | e.unsigned_abs());
    if size < 4 {
        return; // changes nothing: x * e + 8192 is in 0..16384
    }
    for (w, e) in w.into_iter().zip(e) {
        if size < 8192 {
            train_lanes::<N, false>(w, x8, 0, e as i16);
        } else {
            let high = (e + 8192) >> 14;
            train_lanes::<N, true>(w, x8, high as i16, (e - high * 16384) as i16);
        }
    }
}
/// The error is `eh * 16384 + el`. `LARGE`: `eh` may differ from 0.
#[inline(never)]
fn train_lanes<const N: usize, const LARGE: bool>(w: &mut Weights, x8: &[i16; N], eh: i16, el: i16) {
    let mut range = [0; 8]; // stays below 256 if all of -128 <= hi < 128
    for c in 0..N / 8 {
        let (x, mut h) = (load(x8, c), load(&w.hi, c));
        // twice the change, not yet rounded: that is the `+ 1` and dropping the last bit
        let mut lo = zip(load(&w.lo, c), mul_high(x, [el; 8]), |l, t| l + t + 1);
        if LARGE {
            let t = x.map(|x| (x >> 2) * eh);
            lo = zip(lo, t, |l, t| l + (t & 8191));
            h = zip(h, t, |h, t| h + (t >> 13));
        }
        let hi = zip(h, lo, |h, l| h + (l >> 13));
        save(&mut w.lo, c, lo.map(|v| v & 8190));
        save(&mut w.hi, c, hi);
        range = zip(range, hi, |r, h| r | (h + 128));
        if c == 1 {
            range = std::hint::black_box(range); // as in dot(): do not combine too much
        }
    }
    if range.iter().fold(0, |a, v| a | v) & !255 != 0 {
        saturate(w);
    }
}
/// Limits the weights to -2^19..=2^19.
#[cold]
#[inline(never)]
fn saturate(w: &mut Weights) {
    for (h, l) in w.hi.iter_mut().zip(&mut w.lo) {
        if !(-128..128).contains(h) {
            (*h, *l) = ((*h).clamp(-128, 128), 0);
        }
    }
}

#[inline(always)]
fn clamp_w2(v: i64) -> i32 {
    v.clamp(-(1 << 18), 1 << 18) as i32
}

/// Adaptive probability map: "when the network says `st`, what really happens?"
/// Returns the refined probability and the entry to train.
#[inline(always)]
fn apm_get(t: &[i32; APM_BINS], st: i32) -> (i32, usize) {
    let x = (st + 12 * 16384) as usize;
    let (j, f) = ((x >> 14).min(APM_BINS - 2), (x & 16383) as i32 >> 7);
    ((t[j] * (128 - f) + t[j + 1] * f) >> 13, j + (f >= 64) as usize)
}

/// The rows of the two probability maps for a node of the byte's bit tree. `o1`, `o3`:
/// selectors from the context.
#[inline(always)]
fn apm_rows(c0: u32, o1: u32, o3: u32) -> (usize, usize) {
    ((c0 | o1 << 8) as usize & 0xffff, ((o3 ^ c0.wrapping_mul(0x9D5)) & 0xffff) as usize)
}
/// Memory is the bottleneck, and safe Rust has no prefetch instruction. A real load early
/// on does not help much, because the processor soon waits for it. But several loads at
/// once are served in parallel. So [`mix_code`] collects what it will need soon and loads
/// it here, before the work starts. The value has no meaning.
#[inline(always)]
fn load_ahead(rows: impl Iterator<Item = (usize, usize)>, maps: [&[[i32; APM_BINS]; 65536]; 2], buckets: impl Iterator<Item = u32>) {
    let mut sum = buckets.fold(0, |s, x| s ^ x) as i32; // needed first
    for (r1, r2) in rows {
        let (r1, r2) = (&maps[0][r1], &maps[1][r2]);
        sum ^= r1[4] ^ r1[20] ^ r2[4] ^ r2[20];
    }
    std::hint::black_box(sum);
}

/// If prediction errors followed a logistic distribution around `pd32 / 32`: the
/// probability that a pixel is below `x`.
#[inline(always)]
fn edge(x: i32, pd32: i32, slope: i32) -> i32 {
    let v = ((x * 32 - 16 - pd32) as i64 * slope as i64) >> 8;
    squash14(v.clamp(-(SQ_MAX as i64), SQ_MAX as i64) as i32)
}
/// The range that the bits so far leave for a pixel: the logistic distribution at its
/// lower and upper end, and in the middle.
struct Interval {
    a: i32,
    m: i32,
    z: i32,
}
impl Interval {
    /// Probability that the next bit is 1. The middle is at `mid`.
    #[inline(always)]
    fn split(&mut self, mid: i32, pd32: i32, slope: i32) -> u16 {
        self.m = edge(mid, pd32, slope);
        let p = ((self.z - self.m) * 2 + 1) as u64 * 65535 / ((self.z - self.a) * 2 + 3) as u64;
        p.min(65535) as u16
    }
    #[inline(always)]
    fn choose(&mut self, bit: u32) {
        if bit != 0 {
            self.a = self.m;
        } else {
            self.z = self.m;
        }
    }
}

#[inline(always)]
fn bucket_index(mask: u32, h: u32) -> usize {
    (h.wrapping_mul(0x9E37_79B1) >> 7 & mask) as usize
}
/// The slots of context `h`, replacing something else if necessary.
#[inline(always)]
fn find_bucket(t: &mut [u32], mask: u32, h: u32) -> &mut [u32; BUCKET] {
    let x = bucket_index(mask, h);
    let chk = h.wrapping_mul(0x85EB_CA6B) >> 16 | 1;
    let at = (x >> 1) * 2 * BUCKET;
    let (a, b) = t[at..at + 2 * BUCKET].split_at_mut(BUCKET);
    let (Ok(a), Ok(b)) = (<&mut [u32; BUCKET]>::try_from(a), <&mut [u32; BUCKET]>::try_from(b)) else { unreachable!() };
    let (a, b) = if x & 1 != 0 { (b, a) } else { (a, b) };
    let (hit_a, hit_b) = (a[0] == chk, b[0] == chk);
    // otherwise evict the less used one
    let less = (a[0] != 0) & ((b[0] == 0) | (b[1] >> 24 < a[1] >> 24));
    let r = if !hit_a & (hit_b | less) { b } else { a };
    if !(hit_a | hit_b) {
        *r = [SLOT_NEW; BUCKET];
        r[0] = chk;
    }
    r
}
/// `y`: 65535 if the bit was 1, else 0.
#[inline(always)]
fn slot_update(s: Slot, info: u32, bit: u32, y: i32) -> Slot {
    let p = (s & 0xffff) as i32;
    let p = p + (((y - p) * (info & 0xffff) as i32) >> 16);
    let h = s & 0x00ff_0000;
    let h = h << 1 & 0x00ff_0000 | h & 0x0080_0000 | bit << 16;
    let n = (s & 0xff00_0000) + (info >> 3 & 1 << 24);
    p as u32 | h | n
}
#[inline(always)]
fn nudge(p: &mut u16, y: i32, mask: i32) {
    *p = (*p as i32 + ((y - *p as i32) >> 7 & mask)) as u16;
}

const M1: u32 = 0x2F0B_4C47;
const M2: u32 = 0x3D4D_51CB;
const M3: u32 = 0x5BD1_E995;
const M4: u32 = 0x2C92_77B5;
const M5: u32 = 0x6F4F_2A35;
const GOLD: u32 = 0x9E37_79B1;
const GOLD64: u64 = 0x9E37_79B9_7F4A_7C15;

#[inline(always)]
fn m(a: u32, b: u32) -> u32 {
    a.wrapping_mul(b)
}
/// Hash of the last `n` bytes.
#[inline(always)]
fn order(c8: u64, n: u32) -> u32 {
    let v = if n == 8 { c8 } else { c8 & ((1 << (8 * n)) - 1) };
    ((v.wrapping_add(1).wrapping_mul(GOLD64) >> 32) as u32).wrapping_add(n)
}

/// The coding loop, compiled once per context set (`FULL`, with `NA` active
/// contexts and `LANES` mixer inputs) and direction.
///
/// Mixer inputs: two per context, order 0 (2), match, bias in the last lane. The order
/// differs from the C code, which does not matter: their sum is what counts, and only
/// the bias has an initial weight of its own.
fn mix_code<const FULL: usize, const NA: usize, const LANES: usize, const DECODE: bool>(
    mx: &mut Mix,
    c: &mut Rc,
    s: &mut [u8],
    a: usize,
    end: usize,
    par: u32,
) -> Res<()> {
    let mask = mx.tab_mask;
    let row = (par & 16383) as usize;
    let bpp = if par < PAR_CODE { PIX_BPP[(par >> 14 & 3) as usize] } else { 0 };
    // text, binary, records, pixels, x86, ARM64
    let mode = match par {
        PAR_ARM64.. => 5,
        PAR_X86.. => 4,
        _ if bpp != 0 => 3,
        _ => par.min(2) as usize,
    };
    let set = mode.min(3); // code borrows the weights for pixels
    // plain orders come first
    let nord = match (FULL, mode) {
        (1, 0) => 5,
        (1 | 2, _) => 6,
        (_, 2) => 2,
        (_, 3) => 6,
        _ => 4,
    };
    let ctx = contexts(FULL);
    let lane_o0 = 2 * ctx;
    let orders = (1 << nord) - 1;
    let ind = &mut mx.ind[set];
    let (w_c0, w_state, w_final) = (&mut mx.w_c0[set], &mut mx.w_state[set], &mut mx.w_final[set]);
    let (apm1, apm2) = (&mut *mx.apm1, &mut *mx.apm2);
    let per_ctx = (mask as usize + 1) * BUCKET;
    let mut off = [0; 24];
    let noff = if bpp != 0 { pix_offsets(&mut off, row, bpp) } else { 0 };
    let off = &off[..noff];
    let lim = a; // pixels: start of the image
    let mut c8 = last8(s, a);
    let (mut word, mut prev, mut prev2) = (mx.word, mx.prev, mx.prev2);
    let (mut line, mut line2, mut mptr, mut mlen) = (mx.line, mx.line2, mx.mptr, mx.mlen);
    let (skip, mut mhist) = (mx.skip, mx.mhist);
    let s = &mut s[..end];
    let (mut x86, mut arm) = (X86::new(), (mode == 5).then(Arm::new));

    for pos in a..end {
        // ---- contexts for this byte ----
        let c4 = c8 as u32;
        let c1 = c4 & 255;
        let mh = ((c8 & 0xffff_ffff_ffff).wrapping_mul(GOLD64) >> mx.mm_shift) as usize;
        if let Some(arm) = arm.as_mut().filter(|_| (pos as u32).wrapping_sub(par) & 3 == 0) {
            arm.next(c4);
        }
        let (mut col, mut near) = (0u32, c1);
        let (mut pd, mut pd32, mut slope) = (0.0, 0, 0);
        let mut guess = None;
        let mut next = 0; // what follows the match
        let mut sure = false;
        if skip && mhist != 0 {
            // follow the match, even after a mistake
            let ok = s[mptr] as u32 == c1;
            mptr += 1;
            mhist = (mhist * 2 + ok as u32) & 255;
            mlen = if ok { mlen + (mlen < 65535) as i32 } else { 0 };
            if mhist != 0 && mode != 3 {
                next = s[mptr] as u32;
                let g = mx.sure.guess(mlen, mhist, c4, word, next);
                if g.p >= SURE {
                    sure = if DECODE { c.bit_m::<DEC>(g.p as u32, 0) != 0 } else { s[pos] as u32 == next };
                    if !DECODE {
                        c.bit_m::<ENC>(g.p as u32, sure as u32);
                    }
                    mx.sure.learn(&g, sure);
                } else {
                    guess = Some(g);
                }
            }
        }
        let mut ch = next;
        if !sure {
            let mut h = [0u32; MIX_CTX]; // only CTX are used
            match mode {
                0 => {
                    let wh = m(word, M1);
                    let lc = pos - line;
                    let u = line2 + lc; // same column, previous line
                    let up = if u < line && lc < 4096 { s[u] as u32 } else { 0 };
                    let table = m(up << 8 | c1, M3).wrapping_add(m(lc.min(255) as u32, M4)).wrapping_add(9);
                    if FULL == 2 {
                        let up1 = if u + 1 < line && lc < 4096 { s[u + 1] as u32 } else { 0 };
                        for i in 0..6 {
                            h[i] = order(c8, i as u32 + 1);
                        }
                        h[6] = wh.wrapping_add(m(c1, M2)).wrapping_add(77);
                        h[7] = wh ^ m(prev, M3).wrapping_add(991);
                        h[8] = wh ^ m(prev2, M5).wrapping_add(1777);
                        h[9] = table;
                        h[10] = order(c8, 8);
                        h[11] = (wh ^ m(prev, M3).wrapping_add(313)).wrapping_add(m(prev2, M4));
                        h[12] = m(c4 & 0xff_ff00, M1).wrapping_add(1);
                        h[13] = m(up << 16 | up1 << 8 | c1, M2).wrapping_add(m(c4 >> 8 & 255, M3)).wrapping_add(21);
                    } else if FULL == 1 {
                        for (h, n) in h.iter_mut().zip([1, 2, 3, 4, 6]) {
                            *h = order(c8, n);
                        }
                        h[5] = wh ^ m(prev2, M5).wrapping_add(1777);
                        h[6] = wh.wrapping_add(m(c1, M2)).wrapping_add(77);
                        h[7] = wh ^ m(prev, M3).wrapping_add(991);
                        h[8] = table;
                    } else {
                        for (h, n) in h.iter_mut().zip([2, 3, 4, 6]) {
                            *h = order(c8, n);
                        }
                        h[4] = wh ^ m(prev, M3).wrapping_add(991);
                        h[5] = table;
                    }
                }
                1 => {
                    let x0 = m(c4 & 0xff_ff00, M1).wrapping_add(1);
                    let x2 = m(c4 & 0xf0f0_f0f0, M3).wrapping_add(3);
                    if FULL > 0 {
                        for i in 0..6 {
                            h[i] = order(c8, i as u32 + 1);
                        }
                        h[6] = x0;
                        h[7] = m(c4 & 0xff00_ff00, M2).wrapping_add(2);
                        h[8] = x2;
                        h[9] = m(c4 >> 16, M4).wrapping_add(4);
                        if FULL == 2 {
                            h[10] = order(c8, 8);
                            h[11] = m(c4 & 0xffff_ff00, M5).wrapping_add(5);
                            h[12] = m(pos as u32 & 3, M2).wrapping_add(m(c1, M1)).wrapping_add(m(c4 >> 24, M3)).wrapping_add(6);
                            h[13] = (((c8 & 0x00ff_00ff_00ff_00ff).wrapping_mul(GOLD64) >> 32) as u32).wrapping_add(7);
                        }
                    } else {
                        for i in 0..4 {
                            h[i] = order(c8, i as u32 + 1);
                        }
                        h[4] = x0;
                        h[5] = x2;
                    }
                }
                2 => {
                    let up = if pos >= row { s[pos - row] as u32 } else { 0 };
                    let up2 = if pos >= 2 * row { s[pos - 2 * row] as u32 } else { 0 };
                    col = (pos % row) as u32;
                    let k = if FULL > 0 { 6 } else { 2 };
                    if FULL > 0 {
                        for i in 0..6 {
                            h[i] = order(c8, i as u32 + 1);
                        }
                    } else {
                        h[0] = order(c8, 2);
                        h[1] = order(c8, 3);
                    }
                    h[k] = m(up << 8 | c1, M1).wrapping_add(5);
                    h[k + 1] = m(up << 8 | up2, M2).wrapping_add(6);
                    h[k + 2] = m(col << 8 | c1, M3).wrapping_add(7);
                    h[k + 3] = m(col << 8 | up, M4).wrapping_add(8);
                    if FULL == 2 {
                        let upl = if pos > row { s[pos - row - 1] as u32 } else { 0 };
                        let upr = if row > 1 && pos >= row { s[pos - row + 1] as u32 } else { 0 };
                        h[10] = m(up << 16 | upl << 8 | c1, M5).wrapping_add(12);
                        h[11] = m(col << 16 | up << 8 | up2, GOLD).wrapping_add(13);
                        h[12] = m(up << 16 | upr << 8 | c1, 0x2545_F491).wrapping_add(14);
                        h[13] = m(col << 8 | (c4 >> 8 & 255), 0x85EB_CA6B).wrapping_add(15);
                    }
                }
                4 => {
                    col = x86.contexts::<FULL>(&mut h, c4, order(c8, 2), order(c8, 8));
                    near = col;
                }
                5 => {
                    if let Some(arm) = &mut arm {
                        (col, near) = arm.contexts::<FULL>(&mut h, c4, (pos as u32).wrapping_sub(par) & 3);
                    }
                }
                _ => {
                    let ch = pos % bpp;
                    pd = pix_predict(&mut mx.ir[ch & 3], s, pos, lim, off);
                    pd32 = (pd * 32.0 + 0.5) as i32;
                    let px = |o: usize| if pos >= lim + o { s[pos - o] as u32 } else { 0 };
                    let (w, n, nw, ne) = (px(bpp), px(row), px(row + bpp), px(row - bpp));
                    let (p1, p2, pr) = (px(1), px(2), (pd + 0.5) as u32);
                    let gr = (w as i32 + n as i32 - nw as i32).clamp(0, 255) as u32;
                    let ea = if pos >= lim + row + bpp { pix_energy(&mx.ierr, pos, row, bpp) } else { 64 };
                    slope = 13_107_200 / (8 * ea + 30);
                    let eq = [4, 10, 20, 36, 60, 100, 180].iter().filter(|&&x| ea >= x).count() as u32;
                    let e1 = (mx.ierr[pos.wrapping_sub(1) & (PIX_ERR - 1)] as u32 >> 2).min(31);
                    let (v1, v3, v5) = (pr << 3 | eq, w << 16 | n << 8 | nw, p1 << 16 | p2 << 8 | n);
                    let (v6, v7, v8) = (pr << 8 | e1 << 3 | eq >> 1, gr << 3 | eq, n << 8 | ne);
                    if FULL > 0 {
                        h[..10].copy_from_slice(&[pr, v1, w << 8 | n, v3, m(w << 24 | n << 16 | nw << 8 | ne, M1), v5, v6, v7, v8, p1 << 8 | w]);
                        if FULL == 2 {
                            let (nn, ww) = (px(2 * row), px(2 * bpp));
                            h[10] = (pr << 8 | w) + (1 << 24);
                            h[11] = (pr << 8 | n) + (2 << 24);
                            h[12] = (n << 16 | nn << 8 | ne) + (3 << 24);
                            h[13] = (w << 16 | ww << 8 | gr) + (4 << 24);
                        }
                    } else {
                        h[..6].copy_from_slice(&[v1, v3, v5, v6, v7, v8]);
                    }
                    for (i, h) in h[..NA].iter_mut().enumerate() {
                        *h = m(*h ^ (ch as u32) << 28, GOLD).wrapping_add(m(i as u32, M3)).wrapping_add(11);
                    }
                    col = pr;
                }
            }

            // ---- long match: where did the last six bytes occur before? ----
            if skip {
                let at = mx.mm[mh] as usize;
                if mlen < MATCH_MIN && pos >= MATCH_MIN as usize && at != 0 {
                    // a better one?
                    let same = s[..at].iter().rev().zip(s[..pos].iter().rev()).take(32).take_while(|(a, b)| a == b).count() as i32;
                    if same >= MATCH_MIN {
                        (mptr, mlen, mhist) = (at, same, 255);
                    }
                }
            } else if mlen > 0 && s[mptr] as u32 == c1 {
                mptr += 1;
                if mlen < 65535 {
                    mlen += 1;
                }
            } else {
                mlen = 0;
            }
            if pos >= MATCH_MIN as usize {
                let old = std::mem::replace(&mut mx.mm[mh], pos as u32);
                if !skip && mlen == 0 && old != 0 {
                    mptr = old as usize;
                    while mlen < 400 && (mlen as usize) < mptr && s[mptr - 1 - mlen as usize] == s[pos - 1 - mlen as usize] {
                        mlen += 1;
                    }
                    if mlen < MATCH_MIN {
                        mlen = 0;
                    }
                }
            }
            let found = if skip { mhist != 0 } else { mlen > 0 };
            let ml = match mlen {
                ..1 if found => 41 + (mhist >> 1 & 1) as i32,
                ..16 => mlen,
                16..32 => 16 + (mlen - 16) / 4,
                32..400 => 20 + mlen / 32,
                _ => 40,
            } as usize
                & 63;
            let mq = 1 + (mlen >= 16) as usize + (mlen >= 32) as usize;
            let expect = if found { s[mptr] as u32 | 256 } else { 0 };

            let lr = (393 + 5_369_856 / (4096 + mx.seen)) as i32;
            if mx.seen < 1 << 30 {
                mx.seen += 1;
            }
            let wbs = match mode {
                3.. => &mut mx.w_pix[(col as usize & 255) * 8..][..8],
                2 => &mut mx.w_col[(col as usize & 255) * 8..][..8],
                _ => &mut mx.w_c1[c1 as usize * 8..][..8],
            };
            let o3 = m(c4 & 0xff_ffff, GOLD) >> 16;
            let o1 = if mode == 3 { col } else { near };
            let byte = if DECODE { 0 } else { s[pos] as u32 };
            if !DECODE {
                // the whole byte is known
                let nodes = (0..8).map(|b| 128 >> b | byte >> (b + 1));
                let second = m(16 | byte >> 4, M5);
                let tables = mx.tab.get().chunks_exact(per_ctx).zip(&h[..NA]);
                let bucket = |t: &[u32], h: u32| t[bucket_index(mask, h) * BUCKET];
                let buckets = tables.map(|(t, h)| bucket(t, *h) ^ bucket(t, h.wrapping_add(second)));
                load_ahead(nodes.map(|c0| apm_rows(c0, o1, o3)), [apm1, apm2], buckets);
            }
            let mut c0 = 1u32;
            // pixels: two guesses about the spread of the prediction errors
            let mut near = Interval { a: 0, m: 0, z: 65536 };
            let mut wide = Interval { a: 0, m: 0, z: 65536 };

            for b in (0..8u32).rev().step_by(4) {
                // ---- one nibble: a bucket per context ----
                if b == 3 {
                    for h in &mut h[..NA] {
                        *h = h.wrapping_add(m(c0, M5));
                    }
                }
                if DECODE {
                    // the first three levels of the tree
                    let nodes = [c0, c0 * 2, c0 * 2 + 1, c0 * 4, c0 * 4 + 1, c0 * 4 + 2, c0 * 4 + 3];
                    let tables = mx.tab.get().chunks_exact(per_ctx).zip(&h[..NA]);
                    let buckets = tables.map(|(t, h)| t[bucket_index(mask, *h) * BUCKET]);
                    load_ahead(nodes.into_iter().map(|c0| apm_rows(c0, o1, o3)), [apm1, apm2], buckets);
                }
                let mut tabs = mx.tab.get_mut().chunks_exact_mut(per_ctx);
                let cur: [&mut [u32; BUCKET]; NA] = std::array::from_fn(|i| {
                    let Some(t) = tabs.next() else { unreachable!("there is a table for every context") };
                    find_bucket(t, mask, h[i])
                });

                for b in (b - 3..=b).rev() {
                    let depth = 3 - (b & 3);
                    let node = (1 << depth | c0 & ((1 << depth) - 1)) as usize; // slot number, 1..=15
                    let (row1, row2) = apm_rows(c0, o1, o3);
                    let (row1, row2) = (&mut apm1[row1], &mut apm2[row2]);

                    // 1. every context predicts
                    let mut x = [0i16; LANES];
                    let mut known = 0u32;
                    let mut at = [0u16; NA];
                    for i in 0..NA {
                        let q = cur[i][node & 15];
                        let info = count_info(q);
                        let k = ind_index(q, info);
                        at[i] = k as u16;
                        x[i] = weak_input(q as u16, confidence(info));
                        x[ctx + i] = input(ind[i][k]) & known_mask(info) as i16;
                        known |= (info >> 31) << i;
                    }
                    let seen = (32 - (known & orders).leading_zeros()) as usize; // the highest order that is not new
                    let mbit = expect != 0 && expect >> (b + 1) == c0;
                    let ebit = expect >> b & 1;
                    let ms = if mbit { mq } else { 0 };
                    let q0 = &mut mx.order0[(c0 & 255) as usize];
                    let info0 = count_info(*q0);
                    let ip0 = ind_index(*q0, info0);
                    if mode == 3 {
                        let mid = ((c0 << (b + 1) & 255) + (1 << b)) as i32;
                        x[lane_o0] = input(near.split(mid, pd32, slope));
                        x[lane_o0 + 1] = input(wide.split(mid, pd32, slope * 2 / 5));
                    } else {
                        x[lane_o0] = weak_input(*q0 as u16, confidence(info0));
                        x[lane_o0 + 1] = input(ind[MIX_CTX][ip0]) & known_mask(info0) as i16;
                    }
                    if mbit {
                        let st = input(mx.mm_p[ml]);
                        x[lane_o0 + 2] = if ebit != 0 { st } else { -st };
                    }
                    x[LANES - 1] = 77 * 8;
                    let x = &x;

                    // 2. a small gated network combines them
                    let wa = &mut w_c0[(c0 & 255) as usize];
                    let wb = &mut wbs[b as usize & 7];
                    let wc = &mut w_state[(seen * 32 + ms * 8 + b as usize) & 255];
                    let w2 = &mut w_final[(ms * 256 + c0 as usize) & 1023];
                    let (da, dc) = (dot(wa, x), dot(wc, x));
                    let db = if FULL > 0 { dot(wb, x) } else { 0 };
                    let sum = da as i64 * w2[0] as i64 + db as i64 * w2[1] as i64 + dc as i64 * w2[2] as i64;
                    let st = (sum >> 16).clamp(-(SQ_MAX as i64), SQ_MAX as i64) as i32;
                    let p0 = squash14(st);
                    let (q1, a1) = apm_get(row1, st);
                    let (mut p, mut a2) = ((p0 + q1) >> 1, 0);
                    if FULL > 0 {
                        let q2;
                        (q2, a2) = apm_get(row2, st);
                        p = (2 * p0 + 3 * q1 + 3 * q2) >> 3;
                    }
                    let p = p.clamp(1, 65535) as u32;

                    // 3. code the bit
                    let bit = if DECODE { c.bit_m::<DEC>(p, 0) } else { c.bit_m::<ENC>(p, byte >> b & 1) };

                    // 4. learn from it
                    let y = if bit != 0 { 65535 } else { 0 };
                    let e2 = (y - p0) as i64;
                    w2[0] = clamp_w2(w2[0] as i64 + ((e2 * da as i64) >> 23));
                    w2[2] = clamp_w2(w2[2] as i64 + ((e2 * dc as i64) >> 23));
                    let error = |d: i32| ((y - squash14(d)) * lr) >> 10;
                    let target = (bit << 22) as i32;
                    row1[a1] += (target - row1[a1]) >> 6;
                    if FULL > 0 {
                        w2[1] = clamp_w2(w2[1] as i64 + ((e2 * db as i64) >> 23));
                        row2[a2] += (target - row2[a2]) >> 6;
                        train([wa, wb, wc], x, [error(da), error(db), error(dc)]);
                    } else {
                        train([wa, wc], x, [error(da), error(dc)]);
                    }
                    nudge(&mut ind[MIX_CTX][ip0], y, known_mask(info0));
                    *q0 = slot_update(*q0, info0, bit, y);
                    for i in 0..NA {
                        let q = &mut cur[i][node & 15];
                        let info = count_info(*q);
                        nudge(&mut ind[i][at[i] as usize & 1023], y, known_mask(info));
                        *q = slot_update(*q, info, bit, y);
                    }
                    if mbit {
                        nudge(&mut mx.mm_p[ml], if ebit == bit { 65535 } else { 0 }, !0);
                    }
                    if mode == 3 {
                        near.choose(bit);
                        wide.choose(bit);
                    }
                    c0 = c0 * 2 + bit;
                }
            }

            ch = c0 & 255;
            if let Some(g) = guess {
                mx.sure.learn(&g, ch == next);
            }
        }

        // ---- update the history ----
        if DECODE {
            s[pos] = ch as u8;
            if c.bad {
                return Err(Fail::Corrupt);
            }
        }
        if mode == 3 {
            mx.ierr[pos & (PIX_ERR - 1)] = ch.abs_diff(col) as u16;
            mx.ir[(pos % bpp) & 3].update(ch as f64 - pd);
        } else if mode == 4 {
            x86.next((c8 >> 8) as u8, c1 as u8, ch as u8, par & 1 != 0);
        }
        c8 = c8 << 8 | ch as u64;
        if (b'A' as u32..=b'Z' as u32).contains(&ch) {
            ch += 32;
        }
        if (b'a' as u32..=b'z' as u32).contains(&ch) || (b'0' as u32..=b'9' as u32).contains(&ch) || ch >= 128 {
            word = m(word.wrapping_add(ch + 1), M4);
        } else if word != 0 {
            prev2 = prev;
            prev = word;
            word = 0;
        }
        if ch == 10 {
            line2 = line;
            line = pos + 1;
        }
    }
    (mx.word, mx.prev, mx.prev2) = (word, prev, prev2);
    (mx.line, mx.line2, mx.mptr, mx.mlen, mx.mhist) = (line, line2, mptr, mlen, mhist);
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    const W_MAX: i32 = 1 << 19;
    struct Rng(u64);
    impl Rng {
        fn next(&mut self) -> u32 {
            self.0 ^= self.0 << 13;
            self.0 ^= self.0 >> 7;
            self.0 ^= self.0 << 17;
            (self.0 >> 32) as u32
        }
        fn range(&mut self, a: i32, b: i32) -> i32 {
            a + (self.next() % (b - a + 1) as u32) as i32
        }
    }

    /// The split weights must behave exactly like the 32-bit ones of the C library.
    #[test]
    fn mixer_equals_plain_formulas() {
        check_mixer::<16>();
        check_mixer::<24>();
        check_mixer::<32>();
    }
    fn check_mixer<const N: usize>() {
        let mut r = Rng(88172645463325252);
        let mut w = Weights::new(0);
        let mut plain = [0i32; MIX_IN];
        for round in 0..200_000 {
            if round % 50 == 0 {
                for i in 0..MIX_IN {
                    plain[i] = match r.next() % 4 {
                        0 => W_MAX - r.range(0, 9000),
                        1 => -W_MAX + r.range(0, 9000),
                        _ => r.range(-W_MAX, W_MAX),
                    };
                    (w.hi[i], w.lo[i]) = ((plain[i] >> 12) as i16, (plain[i] & 4095) as i16 * 2);
                }
            }
            let large = [2307, -2307, 77, 0];
            let x: [i16; N] = std::array::from_fn(|_| if r.next() % 8 == 0 { large[r.next() as usize % 4] } else { r.range(-2307, 2307) as i16 });
            let e = match r.next() % 4 {
                0 => r.range(-109_054, 109_054),
                1 => [109_054, -109_054, 8192, -8192, 8191, -8193, 0, 24576][r.next() as usize % 8],
                2 => r.range(-9, 9),
                _ => r.range(-20_000, 20_000),
            };
            let want = (0..N).map(|i| (plain[i] * x[i] as i32) >> 10).sum::<i32>();
            let x8 = x.map(|x| x * 8);
            assert_eq!(dot(&w, &x8), want);
            train([&mut w], &x8, [e]);
            for i in 0..N {
                plain[i] = (plain[i] + ((x[i] as i32 * e + 8192) >> 14)).clamp(-W_MAX, W_MAX);
                assert_eq!(w.hi[i] as i32 * 4096 + w.lo[i] as i32 / 2, plain[i], "x {} e {e}", x[i]);
                assert!((0..8192).contains(&w.lo[i]) && w.lo[i] % 2 == 0);
            }
        }
    }

    #[test]
    fn roundtrip_all_modes() {
        let mut r = Rng(5);
        let s: Vec<u8> = (0..9000u32).map(|i| if i % 300 < 200 { b"the quick brown fox\n"[i as usize % 20] } else { (i / 9 + r.next() % 3) as u8 }).collect();
        for (full, skip) in [(0, false), (0, true), (1, false), (1, true), (2, false), (2, true)] {
            for par in [0, 1, 2, 20, 16383, pix_par(33, 1), pix_par(96, 2), pix_par(400, 3), PAR_X86, PAR_X86 + 1, PAR_ARM64, PAR_ARM64 + 3] {
                let mut t = s.clone();
                let mut c = Rc::encoder();
                let mut m = Mix::new(s.len(), full, 12, skip).unwrap();
                m.code(&mut c, &mut t, 0, 5000, par).unwrap();
                let mut fork = m.try_clone().unwrap();
                fork.code(&mut c, &mut t, 5000, s.len(), 0).unwrap();
                let out = c.finish();
                t.fill(0);
                let mut c = Rc::decoder(&out);
                let mut m = Mix::new(s.len(), full, 12, skip).unwrap();
                m.code(&mut c, &mut t, 0, 5000, par).unwrap();
                m.code(&mut c, &mut t, 5000, s.len(), 0).unwrap();
                assert!(t == s, "full {full} par {par} skip {skip}");
            }
        }
    }
}
