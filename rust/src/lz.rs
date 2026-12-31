//! LZ77 with context-coded tokens, in the tradition of LZMA: repeated distances,
//! a 12-state history of token types, literals predicted from their context.
//! The dictionary coder for the fast levels.

use crate::common::*;

const LEN_MIN: usize = 2;
const LEN_MAX: usize = 273;
const LEN_COUNT: usize = LEN_MAX - LEN_MIN + 1;
/// Position classes (alignment).
const PS_MAX: usize = 4;
/// States are 0..=11; the tables have 16 rows so that `state & 15` needs no check.
const STATES: usize = 16;

/// A lighter adaptive bit than `Prob`: speed matters more here.
#[derive(Clone, Copy)]
struct Bit {
    a: u16,
    b: u16,
}
const NEW: Bit = Bit { a: 32768, b: 32768 };

#[inline(always)]
fn lz_bit<const MODE: u8>(c: &mut Rc, p: &mut Bit, bit: bool) -> bool {
    let p1 = (p.a as u32 + p.b as u32) >> 1; // stays well inside 1..=65535
    let bit = c.bit_m::<MODE>(p1, bit as u32) != 0;
    if bit {
        p.a += (65535 - p.a) >> 4;
        p.b += (65535 - p.b) >> 7;
    } else {
        p.a -= p.a >> 4;
        p.b -= p.b >> 7;
    }
    bit
}
/// In 1/256 bit.
#[inline(always)]
fn price(p: Bit, bit: bool) -> u32 {
    bit_cost((p.a as u32 + p.b as u32) >> 1, bit as u32) >> 8
}

struct LenModel {
    choice: Bit,
    choice2: Bit,
    low: [[Bit; 8]; PS_MAX],
    mid: [[Bit; 8]; PS_MAX],
    high: [Bit; 256],
}
struct Lz {
    is_match: [[Bit; PS_MAX]; STATES],
    is_rep: [Bit; STATES],
    is_rep0: [Bit; STATES],
    is_rep0_long: [[Bit; PS_MAX]; STATES],
    is_rep1: [Bit; STATES],
    is_rep2: [Bit; STATES],
    len: LenModel,
    rep_len: LenModel,
    slot: [[Bit; 64]; 4],
    spec: [[Bit; 32]; 16],
    align: [Bit; 16],
    /// Order 1.
    lit: Box<[[Bit; 256]; 256]>,
    /// Right after a match.
    matched: Box<[[[Bit; 256]; 8]; 2]>,
}
/// The last four distances (minus 1) and the recent token types.
#[derive(Clone, Copy, Default)]
struct Hist {
    rep: [u32; 4],
    state: u32,
}

/// Memory of one model, as stated in the frame header: the size of the C structure
/// (which has 12 states and 14 distance classes), part of the format.
pub(crate) const LZ_MEMORY: u64 = 284_560;

impl LenModel {
    const INIT: LenModel = LenModel { choice: NEW, choice2: NEW, low: [[NEW; 8]; PS_MAX], mid: [[NEW; 8]; PS_MAX], high: [NEW; 256] };
}
impl Lz {
    fn new() -> Box<Lz> {
        Box::new(Lz {
            is_match: [[NEW; PS_MAX]; STATES],
            is_rep: [NEW; STATES],
            is_rep0: [NEW; STATES],
            is_rep0_long: [[NEW; PS_MAX]; STATES],
            is_rep1: [NEW; STATES],
            is_rep2: [NEW; STATES],
            len: LenModel::INIT,
            rep_len: LenModel::INIT,
            slot: [[NEW; 64]; 4],
            spec: [[NEW; 32]; 16],
            align: [NEW; 16],
            lit: boxed([NEW; 256]),
            matched: boxed([[NEW; 256]; 8]),
        })
    }
}

#[inline(always)]
fn state_lit(s: u32) -> u32 {
    if s < 4 {
        0
    } else if s < 10 {
        s - 3
    } else {
        s - 6
    }
}
#[inline(always)]
fn state_match(s: u32) -> u32 {
    if s < 7 { 7 } else { 10 }
}
#[inline(always)]
fn state_rep(s: u32) -> u32 {
    if s < 7 { 8 } else { 11 }
}
#[inline(always)]
fn state_short(s: u32) -> u32 {
    if s < 7 { 9 } else { 11 }
}

/// An `nbits` wide number, `N >= 1 << nbits` a power of two.
#[inline(always)]
fn tree<const MODE: u8, const N: usize>(c: &mut Rc, p: &mut [Bit; N], nbits: u32, v: u32) -> u32 {
    let mut r = 1usize;
    for b in (0..nbits).rev() {
        r = r * 2 + lz_bit::<MODE>(c, &mut p[r & (N - 1)], v >> b & 1 != 0) as usize;
    }
    r as u32 - (1 << nbits)
}
/// `v`: length - LEN_MIN.
#[inline(always)]
fn code_len<const MODE: u8>(c: &mut Rc, m: &mut LenModel, ps: usize, v: u32) -> u32 {
    if !lz_bit::<MODE>(c, &mut m.choice, v >= 8) {
        tree::<MODE, 8>(c, &mut m.low[ps], 3, v)
    } else if !lz_bit::<MODE>(c, &mut m.choice2, v >= 16) {
        8 + tree::<MODE, 8>(c, &mut m.mid[ps], 3, v.wrapping_sub(8))
    } else {
        16 + tree::<MODE, 256>(c, &mut m.high, 8, v.wrapping_sub(16))
    }
}
/// `d`: distance - 1.
#[inline(always)]
fn dist_slot(d: u32) -> u32 {
    if d < 4 {
        return d;
    }
    let n = ilog2(d);
    n * 2 + (d >> (n - 1) & 1)
}
#[inline(always)]
fn code_dist<const MODE: u8>(c: &mut Rc, m: &mut Lz, len: usize, d: u32) -> u32 {
    let ls = (len - LEN_MIN).min(3);
    let slot = tree::<MODE, 64>(c, &mut m.slot[ls], 6, if MODE == DEC { 0 } else { dist_slot(d) });
    if slot < 4 {
        return slot;
    }
    let extra = (slot >> 1) - 1;
    let mut v = (2 | slot & 1) << extra;
    if slot < 14 {
        return v | tree::<MODE, 32>(c, &mut m.spec[slot as usize & 15], extra, d & ((1 << extra) - 1));
    }
    for b in (4..extra).rev() {
        v |= c.bit_m::<MODE>(32768, d >> b & 1) << b;
    }
    v | tree::<MODE, 16>(c, &mut m.align, 4, d & 15)
}
/// After a match the byte at the old distance (`mb`) is a strong hint: it did not fit.
#[inline(always)]
fn code_lit<const MODE: u8>(c: &mut Rc, m: &mut Lz, c1: u8, state: u32, mb: u8, v: u8) -> u8 {
    let mut r = 1usize;
    let mut b = 7;
    if state >= 7 {
        let m = &mut m.matched;
        loop {
            let hint = mb >> b & 1;
            let bit = lz_bit::<MODE>(c, &mut m[hint as usize & 1][(c1 >> 5) as usize & 7][r & 255], v >> b & 1 != 0) as u8;
            r = r * 2 + bit as usize;
            if b == 0 {
                return r as u8;
            }
            b -= 1;
            if bit != hint {
                break;
            }
        }
    }
    let p = &mut m.lit[c1 as usize];
    for b in (0..=b).rev() {
        r = r * 2 + lz_bit::<MODE>(c, &mut p[r & 255], v >> b & 1 != 0) as usize;
    }
    r as u8
}

// ---------- decoder ----------

pub(crate) fn lz_decode(c: &mut Rc, s: &mut [u8]) -> Res<()> {
    let mut lz = Lz::new();
    let m = &mut *lz;
    let mut h = Hist::default();
    let pmask = c.bit(32768, 0) as usize * 3;
    let n = s.len();
    let mut pos = 0;
    while pos < n {
        c.check()?;
        let (ps, st, si) = (pos & pmask, h.state, h.state as usize & 15);
        if !lz_bit::<DEC>(c, &mut m.is_match[si][ps], false) {
            let c1 = if pos > 0 { s[pos - 1] } else { 0 };
            let mb = if st >= 7 { s[pos - h.rep[0] as usize - 1] } else { 0 };
            s[pos] = code_lit::<DEC>(c, m, c1, st, mb, 0);
            pos += 1;
            h.state = state_lit(st);
            continue;
        }
        let len;
        if !lz_bit::<DEC>(c, &mut m.is_rep[si], false) {
            len = LEN_MIN + code_len::<DEC>(c, &mut m.len, ps, 0) as usize;
            let d = code_dist::<DEC>(c, m, len, 0);
            h.rep = [d, h.rep[0], h.rep[1], h.rep[2]];
            h.state = state_match(st);
        } else if !lz_bit::<DEC>(c, &mut m.is_rep0[si], false) {
            if !lz_bit::<DEC>(c, &mut m.is_rep0_long[si][ps], false) {
                len = 1;
                h.state = state_short(st);
            } else {
                len = LEN_MIN + code_len::<DEC>(c, &mut m.rep_len, ps, 0) as usize;
                h.state = state_rep(st);
            }
        } else {
            let r = if !lz_bit::<DEC>(c, &mut m.is_rep1[si], false) {
                1
            } else if !lz_bit::<DEC>(c, &mut m.is_rep2[si], false) {
                2
            } else {
                3
            };
            h.rep[..=r].rotate_right(1);
            len = LEN_MIN + code_len::<DEC>(c, &mut m.rep_len, ps, 0) as usize;
            h.state = state_rep(st);
        }
        let dist = h.rep[0] as usize + 1;
        if dist > pos || len > n - pos {
            return Err(Fail::Corrupt);
        }
        if dist >= len {
            s.copy_within(pos - dist..pos - dist + len, pos);
        } else {
            let part = &mut s[pos - dist..pos + len];
            for i in dist..part.len() {
                part[i] = part[i - dist];
            }
        }
        pos += len;
    }
    c.check()
}

// ---------- match finder: hash chains ----------

/// `dist`: distance - 1.
#[derive(Clone, Copy, Default)]
struct Match {
    len: u32,
    dist: u32,
}
struct Finder<'a> {
    s: &'a [u8],
    /// Next position to insert.
    next: usize,
    /// Positions + 1; 0: empty. `h3` and `chain` may be missing (no entries).
    h3: Vec<u32>,
    h4: Vec<u32>,
    chain: Vec<u32>,
    /// Tree: two children per position. Empty: chains are used.
    son: Vec<u32>,
    bits: u32,
    depth: u32,
    nice: usize,
}
const H3_BITS: u32 = 14;

impl Finder<'_> {
    #[inline(always)]
    fn hash4(&self, i: usize) -> usize {
        (le32(self.s, i).wrapping_mul(0x9E37_79B1) >> (32 - self.bits)) as usize
    }
    #[inline(always)]
    fn hash3(&self, i: usize) -> usize {
        ((le32(self.s, i) << 8).wrapping_mul(0x9E37_79B1) >> (32 - H3_BITS)) as usize
    }
    #[inline]
    fn insert(&mut self, to: usize) {
        while self.next < to {
            let i = self.next;
            if i + 4 > self.s.len() {
                self.next = to;
                return;
            }
            let a = self.hash4(i);
            if !self.chain.is_empty() {
                self.chain[i] = self.h4[a];
            }
            self.h4[a] = i as u32 + 1;
            if !self.h3.is_empty() {
                let a = self.hash3(i);
                self.h3[a] = i as u32 + 1;
            }
            self.next = i + 1;
        }
    }
    /// One binary tree per hash value, sorted by the bytes that follow the positions.
    /// Position `i` becomes the root. On the way down the tree is split into the smaller
    /// and the larger ones, and the matches found are the most recent ones of increasing
    /// length. Without `out`, `i` is only inserted. Returns the number of matches.
    #[inline]
    fn tree_step(&mut self, i: usize, mut best: usize, mut out: Option<&mut [Match; LEN_COUNT]>, mut n: usize) -> usize {
        let s = self.s;
        let left = s.len() - i;
        if left < 4 {
            return n;
        }
        let max = left.min(self.nice);
        let a = self.hash4(i);
        let mut cur = self.h4[a] as usize;
        self.h4[a] = i as u32 + 1;
        if !self.h3.is_empty() {
            let a = self.hash3(i);
            self.h3[a] = i as u32 + 1;
        }
        let son = &mut self.son[..];
        let (mut lo, mut hi) = (2 * i, 2 * i + 1);
        let (mut l0, mut l1) = (0, 0); // bytes in common with the neighbours
        for _ in 0..self.depth {
            if cur == 0 {
                break;
            }
            let (b, pair) = (cur - 1, 2 * (cur - 1));
            let mut l: usize = l0.min(l1);
            l += match_len(s, b + l, i + l, max - l);
            if let Some(out) = out.as_deref_mut().filter(|_| l > best) {
                best = l;
                let len = if l == max { match_len(s, b, i, left.min(LEN_MAX)) } else { l };
                out[n] = Match { len: len as u32, dist: (i - cur) as u32 };
                n += 1;
            }
            if l == max {
                // as good as equal: takes its place
                (son[lo], son[hi]) = (son[pair], son[pair + 1]);
                return n;
            }
            if s[b + l] < s[i + l] {
                son[lo] = cur as u32;
                (lo, l0) = (pair + 1, l);
                cur = son[lo] as usize;
            } else {
                son[hi] = cur as u32;
                (hi, l1) = (pair, l);
                cur = son[hi] as usize;
            }
        }
        (son[lo], son[hi]) = (0, 0);
        n
    }
    /// The longest match at `i`, of length 0 if there is none.
    #[inline]
    fn longest(&mut self, i: usize, list: &mut [Match; LEN_COUNT]) -> Match {
        match self.find(i, list) {
            0 => Match::default(),
            k => list[k - 1],
        }
    }
    /// All matches at `i` worth knowing, by increasing length. Returns their number.
    /// With trees, it must be called only once per position.
    #[inline]
    fn find(&mut self, i: usize, out: &mut [Match; LEN_COUNT]) -> usize {
        if self.son.is_empty() {
            self.insert(i);
        } else {
            while self.next < i {
                self.tree_step(self.next, 0, None, 0);
                self.next += 1;
            }
        }
        let s = self.s;
        let left = s.len() - i;
        if left < 4 {
            return 0;
        }
        let max = left.min(LEN_MAX);
        let mut best = 2;
        let mut n = 0;
        if !self.h3.is_empty() {
            let p = self.h3[self.hash3(i)] as usize;
            if p != 0 && i - (p - 1) <= 1 << 16 {
                let l = match_len(s, p - 1, i, max);
                if l > best {
                    best = l;
                    out[n] = Match { len: l as u32, dist: (i - p) as u32 };
                    n += 1;
                }
            }
        }
        if !self.son.is_empty() {
            self.next = i + 1;
            return self.tree_step(i, best, Some(out), n);
        }
        let mut p = self.h4[self.hash4(i)] as usize;
        for _ in 0..self.depth {
            if p == 0 {
                break;
            }
            if best < max && s[p - 1 + best] == s[i + best] {
                let l = match_len(s, p - 1, i, max);
                if l > best {
                    best = l;
                    out[n] = Match { len: l as u32, dist: (i - p) as u32 };
                    n += 1;
                    if l >= self.nice {
                        break;
                    }
                }
            }
            if self.chain.is_empty() {
                break;
            }
            p = self.chain[p - 1] as usize;
        }
        n
    }
}

// ---------- encoder: tokens ----------

struct Enc<'a, 'c> {
    c: &'a mut Rc<'c>,
    m: Box<Lz>,
    s: &'a [u8],
    pos: usize,
    pmask: usize,
    h: Hist,
    f: Finder<'a>,
}

impl Enc<'_, '_> {
    #[inline]
    fn put_lit(&mut self) {
        let (s, p, st) = (self.s, self.pos, self.h.state);
        lz_bit::<ENC>(self.c, &mut self.m.is_match[st as usize & 15][p & self.pmask], false);
        let c1 = if p > 0 { s[p - 1] } else { 0 };
        let mb = if st >= 7 { s[p - self.h.rep[0] as usize - 1] } else { 0 };
        code_lit::<ENC>(self.c, &mut self.m, c1, st, mb, s[p]);
        self.h.state = state_lit(st);
        self.pos += 1;
    }
    /// `r`: 0..=3 repeated distance, 4: new distance `d`.
    #[inline]
    fn put_match(&mut self, r: usize, len: usize, d: u32) {
        let (c, m, h) = (&mut *self.c, &mut *self.m, &mut self.h);
        let (st, si, ps) = (h.state, h.state as usize & 15, self.pos & self.pmask);
        lz_bit::<ENC>(c, &mut m.is_match[si][ps], true);
        lz_bit::<ENC>(c, &mut m.is_rep[si], r < 4);
        if r == 4 {
            code_len::<ENC>(c, &mut m.len, ps, (len - LEN_MIN) as u32);
            code_dist::<ENC>(c, m, len, d);
            h.rep = [d, h.rep[0], h.rep[1], h.rep[2]];
            h.state = state_match(st);
        } else {
            lz_bit::<ENC>(c, &mut m.is_rep0[si], r > 0);
            if r == 0 {
                lz_bit::<ENC>(c, &mut m.is_rep0_long[si][ps], len > 1);
                if len == 1 {
                    h.state = state_short(st);
                    self.pos += 1;
                    return;
                }
            } else {
                lz_bit::<ENC>(c, &mut m.is_rep1[si], r > 1);
                if r > 1 {
                    lz_bit::<ENC>(c, &mut m.is_rep2[si], r > 2);
                }
                h.rep[..=r].rotate_right(1);
            }
            code_len::<ENC>(c, &mut m.rep_len, ps, (len - LEN_MIN) as u32);
            h.state = state_rep(st);
        }
        self.pos += len;
    }

    // ---------- greedy / lazy parsing (efforts 1-3) ----------

    /// Length and index of the best repeated distance, (0, 0) if there is none.
    fn best_rep(&self, i: usize) -> (usize, usize) {
        let max = (self.s.len() - i).min(LEN_MAX);
        let mut best = (0, 0);
        for (k, &r) in self.h.rep.iter().enumerate() {
            let d = r as usize + 1;
            if d > i {
                continue;
            }
            let l = match_len(self.s, i - d, i, max);
            if l >= 2 && l > best.0 {
                best = (l, k);
            }
        }
        best
    }

    fn parse_fast(&mut self, lazy: bool) {
        let mut list = [Match::default(); LEN_COUNT];
        let (mut known, mut ahead) = (usize::MAX, Match::default()); // `ahead`: the match at `known`
        let mut misses = 0usize;
        let n = self.s.len();
        while self.pos < n {
            let m = if known == self.pos { ahead } else { self.f.longest(self.pos, &mut list) };
            let (rl, r) = self.best_rep(self.pos);
            let (mut len, d) = (m.len as usize, m.dist);
            if (len == 3 && d >= 1 << 12) || (len == 4 && d >= 1 << 19) {
                len = 0; // too far for so little
            }
            if rl != 0 && (rl + 1 >= len || (rl + 2 >= len && d >= 512) || (rl + 3 >= len && d >= 32768)) {
                self.put_match(r, rl, 0);
                misses = 0;
                continue;
            }
            if len == 0 {
                // incompressible data: look less and less often
                let run = (1 + (misses >> 6)).min(16);
                misses += 1;
                for _ in 0..run.min(n - self.pos) {
                    self.put_lit();
                }
                continue;
            }
            misses = 0;
            if lazy && len < self.f.nice && self.pos + 1 < n {
                known = self.pos + 1;
                ahead = self.f.longest(known, &mut list);
                let (rl2, _) = self.best_rep(known);
                let (len2, d2) = (ahead.len as usize, ahead.dist);
                if rl2 + 1 > len || len2 > len + 1 || (len2 > len && d2 <= d.wrapping_mul(2)) || (len2 == len && d2 < d >> 7) {
                    self.put_lit();
                    continue;
                }
            }
            self.put_match(4, len, d);
        }
    }
}

// ---------- optimal parsing (efforts 4-5): cheapest path through the next tokens ----------

const OPT: usize = 4096;
const PRICE_REFRESH: usize = 2048;
/// `rep` of a literal.
const LIT: u32 = 5;

#[derive(Clone, Copy, Default)]
struct Node {
    cost: u32,
    prev: u32,
    len: u32,
    dist: u32,
    /// Like the argument `r` of `put_match`, or `LIT`.
    rep: u32,
    h: Hist,
}
struct Prices {
    len: [[[u32; LEN_COUNT]; PS_MAX]; 2],
    slot: [[u32; 64]; 4],
    align: [u32; 16],
    spec: [[u32; 32]; 16],
}

fn tree_price(p: &[Bit], nbits: u32, v: u32) -> u32 {
    let (mut r, mut t) = (1usize, 0);
    for b in (0..nbits).rev() {
        let bit = v >> b & 1 != 0;
        t += price(p[r], bit);
        r = r * 2 + bit as usize;
    }
    t
}
impl Prices {
    fn fill(&mut self, m: &Lz, pmask: usize) {
        for (l, out) in [&m.len, &m.rep_len].into_iter().zip(&mut self.len) {
            let (c0, c1) = (price(l.choice, false), price(l.choice, true));
            let (c10, c11) = (c1 + price(l.choice2, false), c1 + price(l.choice2, true));
            for v in 0..LEN_COUNT - 16 {
                let t = c11 + tree_price(&l.high, 8, v as u32);
                for out in out.iter_mut() {
                    out[v + 16] = t;
                }
            }
            for ps in 0..=pmask {
                for v in 0..8 {
                    out[ps][v] = c0 + tree_price(&l.low[ps], 3, v as u32);
                    out[ps][v + 8] = c10 + tree_price(&l.mid[ps], 3, v as u32);
                }
            }
        }
        for (p, out) in m.slot.iter().zip(&mut self.slot) {
            for (v, t) in (0u32..).zip(out) {
                *t = tree_price(p, 6, v) + if v >= 14 { ((v >> 1) - 5) * 256 } else { 0 };
            }
        }
        for (v, t) in (0..).zip(&mut self.align) {
            *t = tree_price(&m.align, 4, v);
        }
        for k in 4..14 {
            let extra = (k as u32 >> 1) - 1;
            for v in 0..1 << extra {
                self.spec[k][v] = tree_price(&m.spec[k], extra, v as u32);
            }
        }
    }
    #[inline(always)]
    fn dist(&self, len: usize, d: u32) -> u32 {
        let slot = dist_slot(d) as usize;
        self.slot[(len - LEN_MIN).min(3)][slot & 63]
            + if slot >= 14 {
                self.align[d as usize & 15]
            } else if slot >= 4 {
                self.spec[slot][d as usize & ((1 << ((slot >> 1) - 1)) - 1) & 31]
            } else {
                0
            }
    }
}

struct Path {
    o: Vec<Node>,
    last: usize,
}
impl Path {
    #[inline(always)]
    fn relax(&mut self, from: usize, len: usize, cost: u32, dist: u32, rep: u32) {
        let to = from + len;
        while self.last < to {
            self.last += 1;
            self.o[self.last].cost = u32::MAX;
        }
        let o = &mut self.o[to];
        if cost < o.cost {
            (o.cost, o.prev, o.len, o.dist, o.rep) = (cost, from as u32, len as u32, dist, rep);
        }
    }
}

impl Enc<'_, '_> {
    fn lit_price(&self, i: usize, h: &Hist) -> u32 {
        let (s, m) = (self.s, &*self.m);
        let c1 = if i > 0 { s[i - 1] as usize } else { 0 };
        let (v, mut same) = (s[i], h.state >= 7);
        let mb = if same { s[i - h.rep[0] as usize - 1] } else { 0 };
        let lit = &m.lit[c1];
        let (mut r, mut t) = (1usize, 0);
        for b in (0..8).rev() {
            let (bit, hint) = (v >> b & 1, mb >> b & 1);
            t += price(if same { m.matched[hint as usize & 1][c1 >> 5 & 7][r & 255] } else { lit[r & 255] }, bit != 0);
            same &= bit == hint;
            r = r * 2 + bit as usize;
        }
        t
    }

    fn parse_optimal(&mut self) {
        let mut path = Path { o: vec![Node::default(); OPT + LEN_MAX + 1], last: 0 };
        let mut pr = Box::new(Prices { len: [[[0; LEN_COUNT]; PS_MAX]; 2], slot: [[0; 64]; 4], align: [0; 16], spec: [[0; 32]; 16] });
        let mut tokens: Vec<(u32, u32, u32)> = Vec::new();
        let mut m = [Match::default(); LEN_COUNT];
        let mut refresh = 0;
        let (s, n) = (self.s, self.s.len());
        while self.pos < n {
            if self.pos >= refresh {
                pr.fill(&self.m, self.pmask);
                refresh = self.pos + PRICE_REFRESH;
            }
            let base = self.pos;
            path.last = 0;
            path.o[0].cost = 0;
            path.o[0].h = self.h;
            let mut cur = 0;
            'found: loop {
                if cur > 0 {
                    // history after the best way to get here
                    let q = path.o[cur];
                    let mut h = path.o[q.prev as usize].h;
                    match q.rep {
                        LIT => h.state = state_lit(h.state),
                        4 => {
                            h.rep = [q.dist, h.rep[0], h.rep[1], h.rep[2]];
                            h.state = state_match(h.state);
                        }
                        _ if q.len == 1 => h.state = state_short(h.state),
                        r => {
                            h.rep[..=r as usize & 3].rotate_right(1);
                            h.state = state_rep(h.state);
                        }
                    }
                    path.o[cur].h = h;
                }
                let i = base + cur;
                if (cur == path.last && cur >= 64) || cur >= OPT || i >= n {
                    break;
                }
                let Node { cost, h, .. } = path.o[cur];
                let (st, ps) = (h.state as usize & 15, i & self.pmask);
                let left = (n - i).min(LEN_MAX);
                let k = self.f.find(i, &mut m);
                let z = &*self.m;

                if k > 0 && m[k - 1].len as usize >= self.f.nice {
                    // long match: take it and stop looking
                    let Match { len, dist } = m[k - 1];
                    path.relax(cur, len as usize, 0, dist, 4);
                    cur += len as usize;
                    break 'found;
                }
                let pm = cost + price(z.is_match[st][ps], true);
                let (prep, pnew) = (pm + price(z.is_rep[st], true), pm + price(z.is_rep[st], false));
                path.relax(cur, 1, cost + price(z.is_match[st][ps], false) + self.lit_price(i, &h), 0, LIT);
                for r in 0..4 {
                    let d = h.rep[r] as usize + 1;
                    if d > i || s[i - d] != s[i] {
                        continue;
                    }
                    let mut p = prep + price(z.is_rep0[st], r > 0);
                    if r == 0 {
                        path.relax(cur, 1, p + price(z.is_rep0_long[st][ps], false), 0, 0);
                        p += price(z.is_rep0_long[st][ps], true);
                    } else {
                        p += price(z.is_rep1[st], r > 1);
                        if r > 1 {
                            p += price(z.is_rep2[st], r > 2);
                        }
                    }
                    let l = match_len(s, i - d, i, left);
                    if l >= self.f.nice {
                        // long enough: take it and stop looking
                        path.relax(cur, l, 0, 0, r as u32);
                        cur += l;
                        break 'found;
                    }
                    for j in 2..=l {
                        path.relax(cur, j, p + pr.len[1][ps][j - LEN_MIN], 0, r as u32);
                    }
                }
                let mut j = 3;
                for a in &m[..k] {
                    while j <= a.len as usize {
                        path.relax(cur, j, pnew + pr.len[0][ps][j - LEN_MIN] + pr.dist(j, a.dist), a.dist, 4);
                        j += 1;
                    }
                }
                cur += 1;
            }
            tokens.clear();
            let mut t = cur;
            while t > 0 {
                let q = &path.o[t];
                tokens.push((q.rep, q.len, q.dist));
                t = q.prev as usize;
            }
            for &(rep, len, dist) in tokens.iter().rev() {
                if rep == LIT {
                    self.put_lit();
                } else {
                    self.put_match(rep as usize, len as usize, dist);
                }
            }
        }
    }
}

/// `effort`: 1..=5.
pub(crate) fn lz_encode(c: &mut Rc, s: &[u8], effort: usize) {
    struct Cfg(u32, usize, u32, bool, bool, bool); // depth, nice, bits, h3, lazy, optimal
    const CFG: [Cfg; 6] = [
        Cfg(1, 32, 16, false, false, false),
        Cfg(1, 32, 16, false, false, false),
        Cfg(6, 48, 17, true, true, false),
        Cfg(32, 96, 18, true, true, false),
        Cfg(12, 64, 19, true, false, true),
        Cfg(48, 200, 20, true, false, true),
    ];
    let Cfg(depth, nice, mut bits, h3, lazy, optimal) = CFG[effort];
    let n = s.len();
    let (mut text, mut seen) = (0, 0);
    for &x in s.iter().step_by(n / 4096 + 1) {
        text += ((32..127).contains(&x) || x == 10 || x == 13 || x == 9) as usize;
        seen += 1;
    }
    let pmask = if text * 10 < seen * 8 { 3 } else { 0 }; // binary data is often aligned to 4 bytes
    c.bit(32768, (pmask != 0) as u32);
    while bits > 10 && 1 << (bits - 1) > n {
        bits -= 1;
    }
    let f = Finder {
        s,
        next: 0,
        h3: vec![0; if h3 { 1 << H3_BITS } else { 0 }],
        h4: vec![0; 1 << bits],
        chain: vec![0; if depth > 1 && !optimal { n } else { 0 }],
        son: vec![0; if optimal { 2 * n + 2 } else { 0 }],
        bits,
        depth,
        nice,
    };
    let mut x = Enc { c, m: Lz::new(), s, pos: 0, pmask, h: Hist::default(), f };
    if optimal {
        x.parse_optimal();
    } else {
        x.parse_fast(lazy);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn roundtrip() {
        let mut data: Vec<u8> = b"so much depends upon a red wheel barrow glazed with rain water ".repeat(40);
        data.extend((0..9000u32).map(|i| (i.wrapping_mul(i) >> 7) as u8));
        data.extend([0; 3000]);
        for effort in 1..=5 {
            for n in [1, 2, 3, 4, 5, 100, data.len()] {
                let mut c = Rc::encoder();
                lz_encode(&mut c, &data[..n], effort);
                let out = c.finish();
                let mut t = vec![0; n];
                lz_decode(&mut Rc::decoder(&out), &mut t).unwrap();
                assert!(t == data[..n], "effort {effort} n {n}");
            }
        }
    }
}
