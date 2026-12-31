//! Deflate: decode a stream, predict its encoder, rebuild it bit for bit.
//!
//! A deflate stream is a list of decisions: "literal" or "copy n bytes from d
//! bytes back". Different programs decide differently for the same data. We keep
//! the uncompressed data, predict the decisions by imitating zlib's match search,
//! and store only where the prediction fails. Streams written by zlib cost almost
//! nothing; other encoders cost a few percent.

use crate::bits::*;
use crate::common::*;

static LBASE: [u16; 29] = [3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258];
static LEXT: [u8; 29] = [0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0];
static DBASE: [u16; 30] =
    [1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577];
static DEXT: [u8; 30] = [0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13];
static BLORD: [u8; 19] = [16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15];

/// Token: 0 for a literal, else length << 16 | distance.
type Token = u32;

/// Index into `LBASE` by length - 3.
static LEN_SYM: [u8; 256] = {
    let mut t = [0; 256];
    let (mut l, mut s) = (0, 0);
    while l < 256 {
        while s < 28 && LBASE[s + 1] as usize <= l + 3 {
            s += 1;
        }
        t[l] = s as u8;
        l += 1;
    }
    t
};
/// `l`: 3..=258.
#[inline(always)]
fn len_sym(l: u32) -> usize {
    LEN_SYM[l.wrapping_sub(3) as usize & 255] as usize
}
/// `d`: 1..=32768.
#[inline(always)]
fn dist_sym(d: u32) -> usize {
    if d < 5 {
        return d.saturating_sub(1) as usize;
    }
    let n = ilog2(d - 1);
    (n * 2 + ((d - 1) >> (n - 1) & 1)) as usize
}

// ---------- Huffman ----------

const TBITS: u32 = 15;
/// Decoding table: 15 bits of input -> symbol << 4 | length.
type HuffTable = Box<[u16; 1 << TBITS]>;

/// Number of codes per length, and the first code of every length.
fn first_codes(len: &[u8]) -> ([u32; 16], [u32; 16]) {
    let (mut cnt, mut next, mut code) = ([0u32; 16], [0u32; 16], 0);
    for &l in len {
        cnt[l as usize & 15] += 1;
    }
    cnt[0] = 0;
    for b in 1..16 {
        code = (code + cnt[b - 1]) << 1;
        next[b] = code;
    }
    (cnt, next)
}
/// The lowest `l` bits of `c` in reverse order.
fn reversed(c: u32, l: u32) -> u32 {
    if l == 0 { 0 } else { c.reverse_bits() >> (32 - l) }
}
/// False for an invalid set of lengths.
fn huff_table(t: &mut HuffTable, len: &[u8]) -> bool {
    let (cnt, mut next) = first_codes(len);
    let used: u32 = (1..16).map(|b| cnt[b] << (15 - b)).sum();
    let total: u32 = cnt.iter().sum();
    if used > 1 << 15 {
        return false;
    }
    if used < 1 << 15 && !(total <= 1 && cnt[1] == total) {
        return false; // incomplete: only a single code may be
    }
    t.fill(0);
    for (i, &l) in len.iter().enumerate() {
        if l == 0 {
            continue;
        }
        let r = reversed(next[l as usize], l as u32);
        next[l as usize] += 1;
        for x in t[r as usize..].iter_mut().step_by(1 << l) {
            *x = (i as u16) << 4 | l as u16;
        }
    }
    true
}
fn huff_codes(out: &mut [u16], len: &[u8]) {
    let (_, mut next) = first_codes(len);
    for (o, &l) in out.iter_mut().zip(len) {
        *o = 0;
        if l != 0 {
            *o = reversed(next[l as usize & 15], l as u32) as u16;
            next[l as usize & 15] += 1;
        }
    }
}
fn fixed_lens(l: &mut [u8; 288], d: &mut [u8; 32]) {
    l[..144].fill(8);
    l[144..256].fill(9);
    l[256..280].fill(7);
    l[280..].fill(8);
    d.fill(5);
}

const HS: usize = 573;
struct Heap {
    h: [usize; HS + 1],
    n: usize,
    freq: [u32; HS],
    depth: [u8; HS],
}
impl Heap {
    fn smaller(&self, a: usize, b: usize) -> bool {
        self.freq[a] < self.freq[b] || (self.freq[a] == self.freq[b] && self.depth[a] <= self.depth[b])
    }
    fn down(&mut self, mut k: usize) {
        let v = self.h[k];
        let mut j = k * 2;
        while j <= self.n {
            if j < self.n && self.smaller(self.h[j + 1], self.h[j]) {
                j += 1;
            }
            if self.smaller(v, self.h[j]) {
                break;
            }
            self.h[k] = self.h[j];
            k = j;
            j *= 2;
        }
        self.h[k] = v;
    }
}
/// Builds code lengths exactly the way zlib does, ties included. Returns the largest used symbol.
fn zlib_tree(freq0: &[u32], maxlen: usize, len: &mut [u8]) -> usize {
    let elems = freq0.len();
    let mut q = Heap { h: [0; HS + 1], n: 0, freq: [0; HS], depth: [0; HS] };
    let (mut dad, mut bl) = ([0usize; HS], [0usize; HS]);
    let (mut hm, mut mc, mut over, mut cnt) = (HS, -1i32, 0i32, [0i32; 17]);
    q.freq[..elems].copy_from_slice(freq0);
    for i in 0..elems {
        if q.freq[i] != 0 {
            q.n += 1;
            q.h[q.n] = i;
            mc = i as i32;
        }
    }
    while q.n < 2 {
        let v = if mc < 2 {
            mc += 1;
            mc as usize
        } else {
            0
        };
        q.n += 1;
        q.h[q.n] = v;
        q.freq[v] = 1;
    }
    let mc = mc as usize;
    for i in (1..=q.n / 2).rev() {
        q.down(i);
    }
    let mut node = elems;
    loop {
        let a = q.h[1];
        q.h[1] = q.h[q.n];
        q.n -= 1;
        q.down(1);
        let b = q.h[1];
        q.h[hm - 1] = a;
        q.h[hm - 2] = b;
        hm -= 2;
        q.freq[node] = q.freq[a].wrapping_add(q.freq[b]);
        q.depth[node] = q.depth[a].max(q.depth[b]) + 1;
        dad[a] = node;
        dad[b] = node;
        q.h[1] = node;
        node += 1;
        q.down(1);
        if q.n < 2 {
            break;
        }
    }
    hm -= 1;
    q.h[hm] = q.h[1];
    let heap = &q.h;
    let mut h = hm + 1;
    while h < HS {
        let v = heap[h];
        let mut b = bl[dad[v]] + 1;
        if b > maxlen {
            b = maxlen;
            over += 1;
        }
        bl[v] = b;
        if v <= mc {
            cnt[b] += 1;
        }
        h += 1;
    }
    if over > 0 {
        while over > 0 {
            let mut b = maxlen - 1;
            while cnt[b] == 0 {
                b -= 1;
            }
            cnt[b] -= 1;
            cnt[b + 1] += 2;
            cnt[maxlen] -= 1;
            over -= 2;
        }
        for b in (1..=maxlen).rev() {
            let mut k = cnt[b];
            while k != 0 {
                h -= 1;
                let v = heap[h];
                if v <= mc {
                    bl[v] = b;
                    k -= 1;
                }
            }
        }
    }
    for (l, &b) in len.iter_mut().zip(&bl[..elems]) {
        *l = b as u8;
    }
    mc
}

/// Bytes that hold any dynamic block header.
const HEADER_BYTES: usize = 5000 / 8 + 1;

/// Writes a dynamic block header the way zlib does.
fn zlib_header(w: &mut BitW, ll: &[u8], lm: usize, dl: &[u8], dm: usize) {
    let mut sym: Vec<(u8, u8)> = Vec::with_capacity(320); // symbol, extra bits
    for a in [&ll[..=lm], &dl[..=dm]] {
        let (mut prev, mut next, mut cnt) = (-1i32, a[0] as i32, 0i32);
        let (mut maxc, mut minc) = if next == 0 { (138, 3) } else { (7, 4) };
        for i in 0..a.len() {
            let cur = next;
            next = a.get(i + 1).map_or(255, |&x| x as i32);
            cnt += 1;
            if cnt < maxc && cur == next {
                continue;
            }
            if cnt < minc {
                for _ in 0..cnt {
                    sym.push((cur as u8, 0));
                }
            } else if cur != 0 {
                if cur != prev {
                    sym.push((cur as u8, 0));
                    cnt -= 1;
                }
                sym.push((16, (cnt - 3) as u8));
            } else if cnt <= 10 {
                sym.push((17, (cnt - 3) as u8));
            } else {
                sym.push((18, (cnt - 11) as u8));
            }
            cnt = 0;
            prev = cur;
            (maxc, minc) = if next == 0 {
                (138, 3)
            } else if cur == next {
                (6, 3)
            } else {
                (7, 4)
            };
        }
    }
    let (mut f, mut bl, mut code) = ([0u32; 19], [0u8; 19], [0u16; 19]);
    for &(s, _) in &sym {
        f[s as usize] += 1;
    }
    zlib_tree(&f, 7, &mut bl);
    let mut m = 18;
    while m >= 3 && bl[BLORD[m] as usize] == 0 {
        m -= 1;
    }
    huff_codes(&mut code, &bl);
    w.put((lm + 1 - 257) as u32, 5);
    w.put(dm as u32, 5);
    w.put((m + 1 - 4) as u32, 4);
    for &o in &BLORD[..=m] {
        w.put(bl[o as usize] as u32, 3);
    }
    for &(s, ext) in &sym {
        w.put(code[s as usize] as u32, bl[s as usize] as u32);
        if s >= 16 {
            w.put(ext as u32, [2, 3, 7][s as usize - 16]);
        }
    }
}

// ---------- parsing ----------

#[derive(Clone, Copy, Default)]
struct DfBlock {
    kind: u32,
    last: bool,
    ntok: u32,
    stored: u32,
    /// Position and size of the dynamic header in bits.
    hbit: usize,
    hlen: usize,
}
#[derive(Default)]
pub(crate) struct DfParsed {
    pub(crate) raw: Vec<u8>,
    tok: Vec<Token>,
    blk: Vec<DfBlock>,
    /// Bytes consumed.
    pub(crate) used: usize,
}

/// Working state, reused between streams.
pub(crate) struct Df {
    hdr_t: HuffTable,
    lit_t: HuffTable,
    dist_t: HuffTable,
    /// For the fixed code, built once: random data often asks for it.
    fixed: Option<(HuffTable, HuffTable)>,
    pred: Pred,
    tok: Vec<Token>,
}

fn read_header(t: &mut HuffTable, r: &mut BitR, ll: &mut [u8; 288], dl: &mut [u8; 32]) -> bool {
    let (hl, hd, hc) = (r.get(5) as usize + 257, r.get(5) as usize + 1, r.get(4) as usize + 4);
    let (mut bl, mut all) = ([0u8; 19], [0u8; 320]);
    if hl > 286 || hd > 30 {
        return false;
    }
    for &o in &BLORD[..hc] {
        bl[o as usize] = r.get(3) as u8;
    }
    if r.bad || !huff_table(t, &bl) {
        return false;
    }
    let mut i = 0;
    while i < hl + hd {
        let x = t[r.peek(TBITS) as usize];
        if x == 0 {
            return false;
        }
        r.pos += x as usize & 15;
        let (v, c) = match x >> 4 {
            16 if i == 0 => return false,
            16 => (all[i - 1], 3 + r.get(2) as usize),
            17 => (0, 3 + r.get(3) as usize),
            18 => (0, 11 + r.get(7) as usize),
            s => (s as u8, 1),
        };
        if r.bad || i + c > hl + hd {
            return false;
        }
        all[i..i + c].fill(v);
        i += c;
    }
    ll.fill(0);
    dl.fill(0);
    ll[..hl].copy_from_slice(&all[..hl]);
    dl[..hd].copy_from_slice(&all[hl..hl + hd]);
    ll[256] != 0
}

/// Appends `len` bytes from `dist` bytes back. `1 <= dist <= raw.len()`.
#[inline(always)]
fn copy_back(raw: &mut Vec<u8>, dist: usize, len: usize) {
    let from = raw.len() - dist;
    if dist >= len {
        raw.extend_from_within(from..from + len);
    } else {
        for i in from..from + len {
            raw.push(raw[i]);
        }
    }
}

impl Df {
    pub(crate) fn new() -> Df {
        Df { hdr_t: boxed(0), lit_t: boxed(0), dist_t: boxed(0), fixed: None, pred: Pred::new(), tok: Vec::new() }
    }

    /// Decodes the raw deflate stream at the start of `b`. Returns false if it is not a
    /// valid one; `p.raw` then holds what was decoded so far.
    pub(crate) fn parse(&mut self, p: &mut DfParsed, b: &[u8], max_raw: usize) -> bool {
        let n = b.len();
        let mut r = BitR::new(b, 0);
        p.raw.clear();
        p.tok.clear();
        p.blk.clear();
        loop {
            let mut k = DfBlock { last: r.get(1) != 0, kind: r.get(2), ..Default::default() };
            if r.bad || k.kind == 3 {
                return false;
            }
            if k.kind == 0 {
                let pad = r.peek(r.pos.wrapping_neg() as u32 & 7);
                r.pos = (r.pos + 7) & !7;
                let (l, c) = (r.get(16), r.get(16));
                let i = r.pos >> 3;
                if r.bad || pad != 0 || l ^ c != 0xffff || l as usize > n - i || l as usize > max_raw - p.raw.len() {
                    return false;
                }
                p.raw.extend_from_slice(&b[i..i + l as usize]);
                r.pos += l as usize * 8;
                k.stored = l;
            } else {
                let (mut ll, mut dl) = ([0; 288], [0; 32]);
                k.hbit = r.pos;
                let (lit_t, dist_t) = if k.kind == 1 {
                    let (l, d) = self.fixed.get_or_insert_with(|| {
                        let (mut l, mut d) = (boxed(0), boxed(0));
                        fixed_lens(&mut ll, &mut dl);
                        huff_table(&mut l, &ll);
                        huff_table(&mut d, &dl);
                        (l, d)
                    });
                    (&*l, &*d)
                } else {
                    if !read_header(&mut self.hdr_t, &mut r, &mut ll, &mut dl) || !huff_table(&mut self.lit_t, &ll) || !huff_table(&mut self.dist_t, &dl) {
                        return false;
                    }
                    (&self.lit_t, &self.dist_t)
                };
                k.hlen = r.pos - k.hbit;
                loop {
                    let x = lit_t[r.peek(TBITS) as usize];
                    if x == 0 {
                        return false;
                    }
                    r.pos += x as usize & 15;
                    let s = x as usize >> 4;
                    if s == 256 {
                        break;
                    }
                    if r.pos > n * 8 || s > 285 {
                        return false;
                    }
                    if s < 256 {
                        p.raw.push(s as u8);
                        p.tok.push(0);
                    } else {
                        let l = LBASE[s - 257] as u32 + r.get(LEXT[s - 257] as u32);
                        let x = dist_t[r.peek(TBITS) as usize];
                        let s = x as usize >> 4;
                        if x == 0 || s > 29 {
                            return false;
                        }
                        r.pos += x as usize & 15;
                        let d = DBASE[s] as u32 + r.get(DEXT[s] as u32);
                        if d as usize > p.raw.len() || r.bad {
                            return false;
                        }
                        copy_back(&mut p.raw, d as usize, l as usize);
                        p.tok.push(l << 16 | d);
                    }
                    k.ntok += 1;
                    if p.raw.len() > max_raw {
                        return false;
                    }
                }
                if r.bad || r.pos > n * 8 {
                    return false;
                }
            }
            p.blk.push(k);
            if k.last {
                break;
            }
        }
        if r.peek(r.pos.wrapping_neg() as u32 & 7) != 0 {
            return false; // padding must be zero
        }
        p.used = (r.pos + 7) >> 3;
        true
    }
}

// ---------- predicting the decisions ----------

/// zlib's levels with both memory settings, its filtered / RLE / Huffman-only
/// strategies, and a few generic searches for other encoders.
/// Columns: good, lazy, nice, chain (zlib's configuration table); lazy matching;
/// memLevel; Z_FILTERED; 1: Z_RLE, 2: Z_HUFFMAN_ONLY. The index is part of the format.
static PRESET: [[i16; 8]; 36] = [
    [8, 16, 128, 128, 1, 8, 0, 0],
    [32, 258, 258, 4096, 1, 8, 0, 0],
    [4, 4, 8, 4, 0, 8, 0, 0],
    [8, 16, 32, 32, 1, 8, 0, 0],
    [4, 5, 16, 8, 0, 8, 0, 0],
    [4, 6, 32, 32, 0, 8, 0, 0],
    [4, 4, 16, 16, 1, 8, 0, 0],
    [8, 32, 128, 256, 1, 8, 0, 0],
    [32, 128, 258, 1024, 1, 8, 0, 0],
    [8, 16, 128, 128, 1, 9, 0, 0],
    [32, 258, 258, 4096, 1, 9, 0, 0],
    [4, 4, 8, 4, 0, 9, 0, 0],
    [8, 16, 32, 32, 1, 9, 0, 0],
    [4, 5, 16, 8, 0, 9, 0, 0],
    [4, 6, 32, 32, 0, 9, 0, 0],
    [4, 4, 16, 16, 1, 9, 0, 0],
    [8, 32, 128, 256, 1, 9, 0, 0],
    [32, 128, 258, 1024, 1, 9, 0, 0],
    [8, 16, 128, 128, 1, 8, 1, 0],
    [32, 258, 258, 4096, 1, 8, 1, 0],
    [8, 16, 32, 32, 1, 8, 1, 0],
    [4, 4, 16, 16, 1, 8, 1, 0],
    [8, 32, 128, 256, 1, 8, 1, 0],
    [32, 128, 258, 1024, 1, 8, 1, 0],
    [8, 16, 128, 128, 1, 9, 1, 0],
    [32, 258, 258, 4096, 1, 9, 1, 0],
    [8, 16, 32, 32, 1, 9, 1, 0],
    [4, 4, 16, 16, 1, 9, 1, 0],
    [8, 32, 128, 256, 1, 9, 1, 0],
    [32, 128, 258, 1024, 1, 9, 1, 0],
    [0, 0, 0, 0, 0, 8, 0, 1],
    [0, 0, 0, 0, 0, 8, 0, 2],
    [258, 258, 258, 4096, 0, 9, 0, 0],
    [258, 258, 258, 4096, 1, 9, 0, 0],
    [4, 258, 258, 16, 1, 9, 0, 0],
    [4, 258, 258, 64, 1, 9, 0, 0],
];
pub(crate) fn df_preset_ok(preset: usize) -> bool {
    preset < PRESET.len()
}

/// zlib's hash chains. Positions are offset by `base`, so that entries of earlier
/// streams expire without clearing the tables.
struct Pred {
    head: Box<[u32; 1 << 16]>,
    prev: Box<[u32; 1 << 15]>,
    ins: usize,
    /// Position and token of a match found in advance.
    cpos: usize,
    ctok: Token,
    base: u32,
    maxd: u32,
    mask: u32,
    shift: u32,
    good: usize,
    lazy: usize,
    nice: usize,
    chain: i32,
    slow: bool,
    filt: bool,
    rle: i16,
}

impl Pred {
    fn new() -> Pred {
        Pred {
            head: boxed(0),
            prev: boxed(0),
            ins: 0,
            cpos: 0,
            ctok: 0,
            base: 0,
            maxd: 0,
            mask: 0,
            shift: 0,
            good: 0,
            lazy: 0,
            nice: 0,
            chain: 0,
            slow: false,
            filt: false,
            rle: 0,
        }
    }
    fn start(&mut self, preset: usize, wbits: u32) {
        if self.base > 3_000_000_000 || self.base == 0 {
            self.head.fill(0);
            self.base = 1;
        }
        self.ins = 0;
        self.cpos = usize::MAX;
        self.maxd = (1 << wbits) - 262;
        let p = &PRESET[preset];
        self.good = p[0] as usize;
        self.lazy = p[1] as usize;
        self.nice = p[2] as usize;
        self.chain = p[3] as i32;
        self.slow = p[4] != 0;
        self.filt = p[6] != 0;
        self.rle = p[7];
        (self.shift, self.mask) = if p[5] == 9 { (6, 65535) } else { (5, 32767) };
    }
    fn end(&mut self, n: usize) {
        self.base = self.base.saturating_add(n as u32 + 1);
    }
    /// `i + 2 < s.len()`.
    #[inline(always)]
    fn hash(&self, s: &[u8], i: usize) -> usize {
        let t = &s[i..i + 3];
        (((t[0] as u32) << (2 * self.shift) ^ (t[1] as u32) << self.shift ^ t[2] as u32) & self.mask & 0xffff) as usize
    }
    #[inline(always)]
    fn insert(&mut self, s: &[u8], to: usize) {
        for i in self.ins..to.min(s.len().saturating_sub(2)) {
            let h = self.hash(s, i);
            self.prev[i & 32767] = self.head[h];
            self.head[h] = self.base.wrapping_add(i as u32);
        }
        self.ins = self.ins.max(to);
    }
    /// The longest match at `i` if longer than `best`, else 0 (mirrors zlib's `longest_match`).
    #[inline]
    fn search(&self, s: &[u8], i: usize, mut best: usize) -> Token {
        let look = s.len() - i;
        if look < 3 {
            return 0;
        }
        let maxl = look.min(258);
        let nice = self.nice.min(maxl);
        let mut chain = if best >= self.good { self.chain >> 2 } else { self.chain };
        // the first candidate may be maxd away, later ones must be closer; position 0 is never matched
        let here = self.base.wrapping_add(i as u32);
        let lim = if i > self.maxd as usize { here.wrapping_sub(self.maxd) } else { self.base };
        let mut c = self.head[self.hash(s, i)];
        let mut bd = 0;
        if best >= maxl || c <= self.base || here.wrapping_sub(c) > self.maxd {
            return 0;
        }
        while let Some(m) = i.checked_sub(here.wrapping_sub(c) as usize) {
            if s[m + best] == s[i + best] && s[m] == s[i] {
                let l = match_len(s, m, i, maxl);
                if l > best {
                    best = l;
                    bd = here.wrapping_sub(c);
                    if l >= nice {
                        break;
                    }
                }
            }
            let nx = self.prev[(c - self.base) as usize & 32767];
            if nx <= lim || nx >= c {
                break;
            }
            chain -= 1;
            if chain <= 0 {
                break;
            }
            c = nx;
        }
        if bd == 0 || (self.slow && best <= 5 && (self.filt || (best == 3 && bd > 4096))) {
            return 0;
        }
        (best as u32) << 16 | bd
    }
    #[inline]
    fn next(&mut self, s: &[u8], i: usize) -> Token {
        if self.rle != 0 {
            if self.rle == 2 || i == 0 {
                return 0;
            }
            let l = match_len(s, i - 1, i, (s.len() - i).min(258));
            return if l >= 3 { (l as u32) << 16 | 1 } else { 0 };
        }
        self.insert(s, i);
        let t = if self.cpos == i { self.ctok } else { self.search(s, i, 2) };
        if !self.slow || t == 0 {
            return t;
        }
        let l = (t >> 16) as usize;
        if l >= self.lazy {
            return t;
        }
        self.insert(s, i + 1);
        let t2 = if i + 1 < s.len() { self.search(s, i + 1, l) } else { 0 };
        if t2 == 0 {
            return t;
        }
        self.cpos = i + 1;
        self.ctok = t2;
        0
    }
    /// Fast levels do not index the inside of long matches.
    #[inline(always)]
    fn take(&mut self, s: &[u8], i: usize, tok: Token) {
        let l = if tok != 0 { (tok >> 16) as usize } else { 1 };
        if !self.slow && self.rle == 0 && l > self.lazy {
            self.insert(s, i + 1);
            self.ins = i + l;
        }
    }
}

// ---------- coding the decisions ----------

/// Adaptive statistics, shared by a batch.
#[derive(Clone)]
pub(crate) struct DfModel {
    hit: [[Prob; 16]; 10],
    lit: [Prob; 3],
    same_dist: Prob,
    len: [Prob; 256],
    dist_bits: [Prob; 16],
    dist_top: [Prob; 16],
    kind: [[Prob; 4]; 4],
    fin: Prob,
    same_nt: Prob,
    hdr: Prob,
    nt: NumModel,
    hlen: NumModel,
}
impl DfModel {
    pub(crate) fn new() -> DfModel {
        DfModel {
            hit: [[Prob::INIT; 16]; 10],
            lit: [Prob::INIT; 3],
            same_dist: Prob::INIT,
            len: [Prob::INIT; 256],
            dist_bits: [Prob::INIT; 16],
            dist_top: [Prob::INIT; 16],
            kind: [[Prob::INIT; 4]; 4],
            fin: Prob::INIT,
            same_nt: Prob::INIT,
            hdr: Prob::INIT,
            nt: NumModel::INIT,
            hlen: NumModel::INIT,
        }
    }

    /// Length and distance of a match that was not predicted.
    /// `g`: the prediction; `t`: the token to encode, 0 when decoding.
    fn code_match(&mut self, c: &mut Rc, g: Token, t: Token) -> (u32, u32) {
        let l = 3 + c.tree(&mut self.len, 8, (t >> 16).saturating_sub(3));
        if g != 0 && c.prob(&mut self.same_dist, t & 65535 == g & 65535) {
            return (l, g & 65535);
        }
        let v = (t & 65535).saturating_sub(1);
        let nb = if v != 0 { ilog2(v) + 1 } else { 0 };
        let nb = c.tree(&mut self.dist_bits, 4, nb);
        let mut d = (nb > 0) as u32;
        if nb > 1 {
            d = d * 2 + c.prob(&mut self.dist_top[nb as usize & 15], v >> (nb - 2) & 1 != 0) as u32;
        }
        if nb > 2 {
            d = d << (nb - 2) | c.bits(nb - 2, v & ((1 << (nb - 2)) - 1));
        }
        (l, d + 1)
    }
}

impl Df {
    /// Which encoder settings predict the first tokens best?
    pub(crate) fn guess(&mut self, p: &DfParsed, wbits: u32, first: usize) -> usize {
        let q = &mut self.pred;
        let raw = &p.raw[..];
        let (mut best, mut bm) = (first, usize::MAX);
        let lim = p.tok.len().min(4000);
        for preset in std::iter::once(first).chain((0..PRESET.len()).filter(|&k| k != first)) {
            let (mut i, mut bad, mut ti) = (0, 0, 0);
            q.start(preset, wbits);
            'blocks: for b in &p.blk {
                if ti >= lim || bad >= bm {
                    break;
                }
                i += b.stored as usize;
                for _ in 0..b.ntok {
                    if ti >= lim || bad >= bm {
                        break 'blocks;
                    }
                    let t = p.tok[ti];
                    ti += 1;
                    bad += (q.next(raw, i) != t) as usize;
                    q.take(raw, i, t);
                    i += if t != 0 { (t >> 16) as usize } else { 1 };
                }
            }
            q.end(raw.len());
            if bad < bm {
                bm = bad;
                best = preset;
            }
            if bm == 0 {
                break;
            }
        }
        best
    }

    /// Encodes (`given`: the parsed stream and its bytes) or decodes (`None`) the
    /// decisions for `raw`. The deflate stream itself is appended to `w` if present.
    #[allow(clippy::too_many_arguments)]
    pub(crate) fn code(
        &mut self,
        m: &mut DfModel,
        c: &mut Rc,
        raw: &[u8],
        preset: usize,
        wbits: u32,
        given: Option<(&DfParsed, &[u8])>,
        mut w: Option<&mut BitW>,
    ) -> Res<()> {
        let n = raw.len();
        let q = &mut self.pred;
        let (mut i, mut bi, mut ti) = (0, 0, 0);
        let (mut last_nt, mut hist, mut last_kind, mut fin) = (16383u32, 0usize, 3, false);
        q.start(preset, wbits);
        while !fin {
            c.check()?;
            let b = given.map_or(DfBlock::default(), |(p, _)| p.blk[bi]);
            bi += 1;
            fin = c.prob(&mut m.fin, b.last);
            let km = &mut m.kind[last_kind];
            let high = c.prob(&mut km[0], b.kind >> 1 != 0) as usize;
            let kind = high * 2 + c.prob(&mut km[1 + high], b.kind & 1 != 0) as usize;
            if kind == 3 {
                return Err(Fail::Corrupt);
            }
            last_kind = kind;
            if let Some(w) = &mut w {
                if given.is_none() {
                    w.out.check()?; // (the encoder compares the result anyway)
                }
                w.put(fin as u32, 1);
                w.put(kind as u32, 2);
            }
            if kind == 0 {
                let l = c.bits(16, b.stored);
                if l as usize > n - i {
                    return Err(Fail::Corrupt);
                }
                if let Some(w) = &mut w {
                    w.align();
                    w.put(l, 16);
                    w.put(l ^ 0xffff, 16);
                    w.out.put(&raw[i..i + l as usize]);
                }
                i += l as usize;
                if fin && i != n {
                    return Err(Fail::Corrupt);
                }
                continue;
            }
            let start = i;
            let (mut want, mut lf, mut df) = (0, [0u32; 286], [0u32; 30]);
            lf[256] = 1;
            if !fin {
                let same = c.prob(&mut m.same_nt, b.ntok == last_nt);
                want = if same { last_nt } else { c.num(&mut m.nt, b.ntok) };
                last_nt = want;
            }
            self.tok.clear();
            while if fin { i < n } else { self.tok.len() < want as usize } {
                if i >= n || c.bad {
                    return Err(Fail::Corrupt);
                }
                let g = q.next(raw, i);
                let mut t = 0;
                if let Some((p, _)) = given {
                    t = p.tok[ti];
                    ti += 1;
                }
                let (k, lk) = match g >> 16 {
                    0 => (0, 0),
                    l @ ..8 => (l as usize - 2, (l >= 5) as usize),
                    8..16 => (6, 1),
                    16..32 => (7, 2),
                    32..258 => (8, 2),
                    _ => (9, 2),
                };
                let ok = c.prob(&mut m.hit[k][hist & 15], t == g);
                hist = hist << 1 | !ok as usize;
                if ok {
                    t = g;
                } else if g != 0 && c.prob(&mut m.lit[lk], t == 0) {
                    t = 0;
                } else {
                    let (l, d) = m.code_match(c, g, t);
                    if l as usize > n - i || d as usize > i || d > 32768 {
                        return Err(Fail::Corrupt);
                    }
                    t = l << 16 | d;
                    if given.is_none() && match_len(raw, i - d as usize, i, l as usize) != l as usize {
                        return Err(Fail::Corrupt);
                    }
                }
                q.take(raw, i, t);
                self.tok.push(t);
                if t != 0 {
                    lf[257 + len_sym(t >> 16)] += 1;
                    df[dist_sym(t & 65535)] += 1;
                    i += (t >> 16) as usize;
                } else {
                    lf[raw[i] as usize] += 1;
                    i += 1;
                }
            }
            // Huffman codes: would zlib have built them like this? If not, keep the header bits.
            let (mut ll, mut dl) = ([0u8; 288], [0u8; 32]);
            if kind == 2 {
                let mut header = [0; HEADER_BYTES];
                let mut h = BitW::new(&mut header);
                let (lm, dm) = (zlib_tree(&lf, 15, &mut ll), zlib_tree(&df, 15, &mut dl));
                zlib_header(&mut h, &ll, lm, &dl, dm);
                let mut hl = h.bits();
                h.align();
                let mut a = BitR::new(given.map_or(&[], |(_, src)| src), b.hbit);
                let same = b.hlen == hl && {
                    let (mut a, mut z) = (a, BitR::new(h.out.data(), 0));
                    (0..hl).all(|_| a.get(1) == z.get(1))
                };
                if !c.prob(&mut m.hdr, same) {
                    hl = c.num(&mut m.hlen, b.hlen as u32) as usize;
                    if hl > 5000 {
                        return Err(Fail::Corrupt);
                    }
                    let mut h = BitW::new(&mut header);
                    for _ in 0..hl {
                        let bit = if given.is_some() { a.get(1) } else { 0 };
                        h.put(c.bits(1, bit), 1);
                    }
                    h.align();
                    let mut z = BitR::new(h.out.data(), 0);
                    if hl == 0 || !read_header(&mut self.hdr_t, &mut z, &mut ll, &mut dl) || z.pos != hl {
                        return Err(Fail::Corrupt);
                    }
                }
                if let Some(w) = &mut w {
                    let mut z = BitR::new(&header, 0);
                    for _ in 0..hl {
                        w.put(z.get(1), 1);
                    }
                }
            } else {
                fixed_lens(&mut ll, &mut dl);
            }
            if let Some(w) = &mut w {
                let (mut lc, mut dc) = ([0u16; 288], [0u16; 32]);
                huff_codes(&mut lc, &ll);
                huff_codes(&mut dc, &dl);
                let mut p = start;
                for &t in &self.tok {
                    if t == 0 {
                        let x = raw[p] as usize;
                        w.put(lc[x] as u32, ll[x] as u32);
                        p += 1;
                        continue;
                    }
                    let (len, dist) = (t >> 16, t & 65535);
                    let (s, ds) = (len_sym(len), dist_sym(dist));
                    w.put(lc[257 + s] as u32, ll[257 + s] as u32);
                    w.put(len - LBASE[s] as u32, LEXT[s] as u32);
                    w.put(dc[ds] as u32, dl[ds] as u32);
                    w.put(dist - DBASE[ds] as u32, DEXT[ds] as u32);
                    p += len as usize;
                }
                w.put(lc[256] as u32, ll[256] as u32);
            }
        }
        if let Some(w) = w {
            w.align();
        }
        q.end(n);
        c.check()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn symbols() {
        for l in 3..=258 {
            assert_eq!(len_sym(l), LBASE.iter().rposition(|&b| b as u32 <= l).unwrap());
        }
        for d in 1..=32768 {
            assert_eq!(dist_sym(d), DBASE.iter().rposition(|&b| b as u32 <= d).unwrap());
        }
    }

    /// A fixed-code block written by hand: "abcabcabcabcabc" as three literals and a copy.
    #[test]
    fn parse_and_rebuild() {
        let mut buf = [0; 100];
        let mut w = BitW::new(&mut buf);
        w.put(1, 1);
        w.put(1, 2);
        let (mut ll, mut dl, mut lc) = ([0; 288], [0; 32], [0; 288]);
        fixed_lens(&mut ll, &mut dl);
        huff_codes(&mut lc, &ll);
        for x in *b"abc" {
            w.put(lc[x as usize] as u32, ll[x as usize] as u32);
        }
        w.put(lc[257 + len_sym(12)] as u32, 7);
        w.put(12 - 11, 1);
        w.put(reversed(2, 5), 5); // distance 3
        w.put(lc[256] as u32, 7);
        w.align();
        let src = w.out.data().to_vec();
        let (mut d, mut p) = (Df::new(), DfParsed::default());
        assert!(d.parse(&mut p, &src, 1000));
        assert_eq!((&p.raw[..], p.used), (&b"abcabcabcabcabc"[..], src.len()));
        assert!(!d.parse(&mut p, &src[..src.len() - 1], 1000));
        assert!(!d.parse(&mut p, &src, 14));
        assert!(d.parse(&mut p, &src, 15));
        for preset in 0..PRESET.len() {
            let mut buf = vec![0; src.len()];
            let (mut c, mut out) = (Rc::encoder(), BitW::new(&mut buf));
            d.code(&mut DfModel::new(), &mut c, &p.raw, preset, 15, Some((&p, &src)), Some(&mut out)).unwrap();
            assert_eq!(out.out.data(), src);
            let coded = c.finish();
            let decode = |buf: &mut [u8]| {
                let mut out = BitW::new(buf);
                Df::new().code(&mut DfModel::new(), &mut Rc::decoder(&coded), &p.raw, preset, 15, None, Some(&mut out))?;
                out.out.check()
            };
            buf.fill(0);
            decode(&mut buf).unwrap();
            assert_eq!(buf, src, "preset {preset}");
            assert!(decode(&mut buf[1..]).is_err());
        }
    }
}
