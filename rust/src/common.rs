//! Definitions shared by every module: errors, buffers, checksums, numeric
//! tables and the binary arithmetic coder (`common.c`, `common.h`).

/// Why a job gave up. The public [`crate::Error`] is built from this at the border.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Fail {
    Corrupt,
    Memory,
}
pub(crate) type Res<T> = Result<T, Fail>;

/// Length of a segment.
pub(crate) const SEG: usize = 32768;
pub(crate) const SEG_GEN: u8 = 0;
pub(crate) const SEG_MONO: u8 = 1;
pub(crate) const SEG_STEREO: u8 = 2;
pub(crate) const SEG_PIX8: u8 = 3;
pub(crate) const SEG_RAW: u8 = 4;
/// Like [`SEG_RAW`], it has no parameter.
pub(crate) const SEG_TEXT: u8 = 5;
pub(crate) const SEG_KINDS: usize = 6;

// ---------- memory ----------

/// `n` zeros, or `Fail::Memory` if the system refuses. (`vec![0; n]` alone would
/// abort the process; the sizes may come from a damaged file.)
pub(crate) fn zeroed<T: Copy + Default>(n: usize) -> Res<Vec<T>> {
    // (below 64 MiB a refusal is unlikely, and freeing the probe would make glibc serve
    // later requests from recycled memory, which then has to be cleared)
    if n.saturating_mul(size_of::<T>()) >= 1 << 26 {
        let mut probe: Vec<T> = Vec::new();
        probe.try_reserve_exact(n).map_err(|_| Fail::Memory)?;
        std::hint::black_box(&probe); // or the optimizer removes the allocation
    }
    Ok(vec![T::default(); n]) // untouched pages stay unused
}

/// A fixed-size array that is built on the heap.
pub(crate) fn boxed<T: Clone, const N: usize>(v: T) -> Box<[T; N]> {
    match vec![v; N].into_boxed_slice().try_into() {
        Ok(b) => b,
        Err(_) => unreachable!("the length is N"),
    }
}

// ---------- buffers ----------

pub(crate) fn put_varint(b: &mut Vec<u8>, mut v: u64) {
    while v >= 128 {
        b.push((v & 127) as u8 | 128);
        v >>= 7;
    }
    b.push(v as u8);
}

/// Bounded reader.
pub(crate) struct Rd<'a> {
    pub(crate) b: &'a [u8],
    pub(crate) pos: usize,
}

impl<'a> Rd<'a> {
    pub(crate) fn new(b: &'a [u8]) -> Self {
        Rd { b, pos: 0 }
    }
    pub(crate) fn left(&self) -> usize {
        self.b.len() - self.pos
    }
    pub(crate) fn bytes(&mut self, n: u64) -> Res<&'a [u8]> {
        if n > self.left() as u64 {
            return Err(Fail::Corrupt);
        }
        let p = &self.b[self.pos..self.pos + n as usize];
        self.pos += n as usize;
        Ok(p)
    }
    pub(crate) fn u8(&mut self) -> Res<u8> {
        Ok(self.bytes(1)?[0])
    }
    pub(crate) fn varint(&mut self) -> Res<u64> {
        let mut v = 0u64;
        for s in (0..64).step_by(7) {
            let b = self.u8()?;
            if s == 63 && b > 1 {
                break;
            }
            v |= ((b & 127) as u64) << s;
            if b < 128 {
                return Ok(v);
            }
        }
        Err(Fail::Corrupt)
    }
}

#[inline(always)]
pub(crate) fn le16(b: &[u8], i: usize) -> u32 {
    u16::from_le_bytes([b[i], b[i + 1]]) as u32
}
#[inline(always)]
pub(crate) fn be16(b: &[u8], i: usize) -> u32 {
    u16::from_be_bytes([b[i], b[i + 1]]) as u32
}
#[inline(always)]
pub(crate) fn le32(b: &[u8], i: usize) -> u32 {
    let b = &b[i..i + 4];
    u32::from_le_bytes([b[0], b[1], b[2], b[3]])
}
#[inline(always)]
pub(crate) fn be32(b: &[u8], i: usize) -> u32 {
    let b = &b[i..i + 4];
    u32::from_be_bytes([b[0], b[1], b[2], b[3]])
}
#[inline(always)]
pub(crate) fn le64(b: &[u8], i: usize) -> u64 {
    let b = &b[i..i + 8];
    u64::from_le_bytes([b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]])
}
/// Does `b` hold `what` at position `i`?
#[inline]
pub(crate) fn has(b: &[u8], i: usize, what: &[u8]) -> bool {
    b.get(i..).is_some_and(|t| t.starts_with(what))
}
/// Rounded down; `v >= 1`.
#[inline(always)]
pub(crate) fn ilog2(v: u32) -> u32 {
    31 - (v | 1).leading_zeros()
}
/// The up to eight bytes before `pos`, the most recent one in the low byte.
#[inline]
pub(crate) fn last8(s: &[u8], pos: usize) -> u64 {
    if pos >= 8 {
        return le64(s, pos - 8).swap_bytes();
    }
    s[..pos].iter().fold(0, |v, &b| v << 8 | b as u64)
}
/// Length of the common prefix of `s[a..]` and `s[b..]`, at most `max`. `a < b`, `b + max <= s.len()`.
#[inline]
pub(crate) fn match_len(s: &[u8], a: usize, b: usize, max: usize) -> usize {
    let (x, y) = (&s[a..a + max], &s[b..b + max]);
    let mut l = 0;
    while l + 8 <= max {
        let d = le64(x, l) ^ le64(y, l);
        if d != 0 {
            return l + (d.trailing_zeros() >> 3) as usize;
        }
        l += 8;
    }
    while l < max && x[l] == y[l] {
        l += 1;
    }
    l
}

// ---------- checksums ----------

static CRC: [[u32; 256]; 8] = crc_tables();
const fn crc_tables() -> [[u32; 256]; 8] {
    let mut t = [[0u32; 256]; 8];
    let mut i = 0;
    while i < 256 {
        let mut v = i as u32;
        let mut k = 0;
        while k < 8 {
            v = if v & 1 != 0 { v >> 1 ^ 0xEDB8_8320 } else { v >> 1 };
            k += 1;
        }
        t[0][i] = v;
        i += 1;
    }
    let mut k = 1;
    while k < 8 {
        let mut i = 0;
        while i < 256 {
            t[k][i] = t[k - 1][i] >> 8 ^ t[0][(t[k - 1][i] & 255) as usize];
            i += 1;
        }
        k += 1;
    }
    t
}
pub(crate) fn crc32(b: &[u8]) -> u32 {
    let mut c = !0u32;
    let mut it = b.chunks_exact(8);
    for q in &mut it {
        let v = le64(q, 0) ^ c as u64;
        c = 0;
        for (k, t) in CRC.iter().enumerate() {
            c ^= t[(v >> (56 - 8 * k)) as usize & 255];
        }
    }
    for &x in it.remainder() {
        c = c >> 8 ^ CRC[0][((c ^ x as u32) & 255) as usize];
    }
    !c
}
pub(crate) fn adler32(b: &[u8]) -> u32 {
    let (mut a, mut s) = (1u32, 0u32);
    for part in b.chunks(5552) {
        for &x in part {
            a += x as u32;
            s += a;
        }
        a %= 65521;
        s %= 65521;
    }
    s << 16 | a
}

const P1: u64 = 0x9E37_79B1_85EB_CA87;
const P2: u64 = 0xC2B2_AE3D_27D4_EB4F;
const P3: u64 = 0x1656_67B1_9E37_79F9;
const P4: u64 = 0x85EB_CA77_C2B2_AE63;
const P5: u64 = 0x27D4_EB2F_1656_67C5;
#[inline(always)]
fn xx_round(a: u64, v: u64) -> u64 {
    a.wrapping_add(v.wrapping_mul(P2)).rotate_left(31).wrapping_mul(P1)
}
/// XXH64 with seed 0.
pub(crate) fn xxh64(b: &[u8]) -> u64 {
    let mut rest = b;
    let mut h;
    if b.len() >= 32 {
        let mut v = [P1.wrapping_add(P2), P2, 0, 0u64.wrapping_sub(P1)];
        let mut it = b.chunks_exact(32);
        for q in &mut it {
            for (i, x) in v.iter_mut().enumerate() {
                *x = xx_round(*x, le64(q, 8 * i));
            }
        }
        rest = it.remainder();
        h = v[0].rotate_left(1).wrapping_add(v[1].rotate_left(7)).wrapping_add(v[2].rotate_left(12)).wrapping_add(v[3].rotate_left(18));
        for x in v {
            h = (h ^ xx_round(0, x)).wrapping_mul(P1).wrapping_add(P4);
        }
    } else {
        h = P5;
    }
    h = h.wrapping_add(b.len() as u64);
    let mut it = rest.chunks_exact(8);
    for q in &mut it {
        h = (h ^ xx_round(0, le64(q, 0))).rotate_left(27).wrapping_mul(P1).wrapping_add(P4);
    }
    rest = it.remainder();
    if rest.len() >= 4 {
        h = (h ^ (le32(rest, 0) as u64).wrapping_mul(P1)).rotate_left(23).wrapping_mul(P2).wrapping_add(P3);
        rest = &rest[4..];
    }
    for &x in rest {
        h = (h ^ (x as u64).wrapping_mul(P5)).rotate_left(11).wrapping_mul(P1);
    }
    h = (h ^ h >> 33).wrapping_mul(P2);
    h = (h ^ h >> 29).wrapping_mul(P3);
    h ^ h >> 32
}

// ---------- numeric tables ----------
// Probabilities are 16 bit, P(bit = 1). The logistic domain ("stretch") is
// ln(p / (1 - p)): 8 fraction bits for model inputs, 14 for mixer output.
//
// exp and ln are built from + - * / on binary64 only, so that every platform and
// every port computes the same entries. Here the compiler evaluates them.

pub(crate) static STRETCH: [i16; 4096] = stretch_table();
pub(crate) static SQUASH: [u16; 3074] = squash_table();
/// -log2(p) in 1/65536 bit.
pub(crate) static COST: [u32; 4096] = cost_table();

const fn det_exp(x: f64) -> f64 {
    let y = x / 1024.0;
    let mut r = 1.0;
    let mut k = 12;
    while k > 0 {
        r = 1.0 + r * y / k as f64;
        k -= 1;
    }
    k = 0;
    while k < 10 {
        r *= r;
        k += 1;
    }
    r
}
/// Halley's method; |ln y| <= 10 converges well within 12 steps.
const fn det_ln(y: f64) -> f64 {
    let mut z = 0.0;
    let mut k = 0;
    while k < 12 {
        let e = det_exp(z);
        z += 2.0 * (y - e) / (y + e);
        k += 1;
    }
    z
}
const fn round_d(v: f64) -> i32 {
    if v < 0.0 { -((0.5 - v) as i32) } else { (v + 0.5) as i32 }
}
#[allow(long_running_const_eval)]
const fn stretch_table() -> [i16; 4096] {
    let mut t = [0; 4096];
    let mut i = 0;
    while i < 4096 {
        let p = (i as f64 + 0.5) / 4096.0;
        t[i] = round_d(det_ln(p / (1.0 - p)) * 256.0) as i16;
        i += 1;
    }
    t
}
#[allow(long_running_const_eval)]
const fn cost_table() -> [u32; 4096] {
    let ln2 = det_ln(2.0);
    let mut t = [0; 4096];
    let mut i = 0;
    while i < 4096 {
        let p = (i as f64 + 0.5) / 4096.0;
        t[i] = round_d(-det_ln(p) / ln2 * 65536.0) as u32;
        i += 1;
    }
    t
}
const fn squash_table() -> [u16; 3074] {
    let mut t = [0; 3074];
    let mut i = 0;
    while i < 3074 {
        let v = round_d(65536.0 / (1.0 + det_exp(-(i as f64 - 1536.0) / 128.0)));
        t[i] = if v > 65535 { 65535 } else { v as u16 };
        i += 1;
    }
    t
}

#[inline(always)]
pub(crate) fn stretch16(p16: u16) -> i32 {
    STRETCH[(p16 >> 4) as usize] as i32
}
pub(crate) const SQ_MAX: i32 = 12 * 16384 - 1;
/// `x`: 14 fraction bits; result 0..=65535.
#[inline(always)]
pub(crate) fn squash14(x: i32) -> i32 {
    let x = (x.clamp(-SQ_MAX, SQ_MAX) + 12 * 16384) as u32;
    let (i, f) = ((x >> 7) as usize, x & 127);
    ((SQUASH[i] as u32 * (128 - f) + SQUASH[i + 1] as u32 * f) >> 7) as i32
}

// ---------- binary arithmetic coder ----------

pub(crate) const ENC: u8 = 0;
pub(crate) const DEC: u8 = 1;
/// Only measures the cost.
pub(crate) const DRY: u8 = 2;

pub(crate) struct Rc<'a> {
    low: u64,
    range: u64,
    code: u64,
    /// `DRY`: accumulated cost in 1/65536 bit.
    pub(crate) cost: u64,
    /// `ENC`: the coded data.
    pub(crate) out: Vec<u8>,
    input: &'a [u8],
    ipos: usize,
    mode: u8,
    /// `DEC`: the input ended long ago. The decoded values are meaningless from then
    /// on; decoding loops check this and return an error.
    pub(crate) bad: bool,
}

#[inline(always)]
pub(crate) fn bit_cost(p1: u32, bit: u32) -> u32 {
    let q = (if bit != 0 { p1 } else { 65536 - p1 }) >> 4;
    COST[q.min(4095) as usize]
}

impl<'a> Rc<'a> {
    fn new(mode: u8) -> Self {
        Rc { low: 0, range: !0, code: 0, cost: 0, out: Vec::new(), input: &[], ipos: 0, mode, bad: false }
    }
    pub(crate) fn encoder() -> Rc<'static> {
        Rc::new(ENC)
    }
    pub(crate) fn dry() -> Rc<'static> {
        Rc::new(DRY)
    }
    pub(crate) fn decoder(input: &'a [u8]) -> Self {
        let mut c = Rc::new(DEC);
        c.input = input;
        c.code = (c.next32() as u64) << 32;
        c.code |= c.next32() as u64;
        c
    }
    #[inline(always)]
    pub(crate) fn decoding(&self) -> bool {
        self.mode == DEC
    }
    /// Has the decoder run out of input?
    #[inline(always)]
    pub(crate) fn check(&self) -> Res<()> {
        if self.bad { Err(Fail::Corrupt) } else { Ok(()) }
    }

    #[inline(never)]
    fn next32(&mut self) -> u32 {
        if let Some(q) = self.input.get(self.ipos..self.ipos + 4) {
            self.ipos += 4;
            return be32(q, 0);
        }
        let mut v = 0;
        for _ in 0..4 {
            v <<= 8;
            if self.ipos < self.input.len() {
                v |= self.input[self.ipos] as u32;
            } else if self.ipos >= self.input.len() + 8 {
                self.bad = true; // the encoder drops at most 4 zero bytes
                return 0;
            }
            self.ipos += 1;
        }
        v
    }
    #[cold]
    fn carry(&mut self) {
        for b in self.out.iter_mut().rev() {
            *b = b.wrapping_add(1);
            if *b != 0 {
                break;
            }
        }
    }
    #[inline(never)]
    fn flush32(&mut self) {
        self.out.extend_from_slice(&((self.low >> 32) as u32).to_be_bytes());
        self.low <<= 32;
        self.range <<= 32;
    }
    /// The coded data, for `ENC`.
    pub(crate) fn finish(mut self) -> Vec<u8> {
        if self.mode != ENC {
            return Vec::new();
        }
        let v = self.low.wrapping_add(0xffff_ffff); // any value in [low, low + range) will do
        if v < self.low {
            self.carry();
        }
        self.out.extend_from_slice(&((v >> 32) as u32).to_be_bytes());
        for _ in 0..4 {
            if self.out.last() == Some(&0) {
                self.out.pop();
            }
        }
        self.out
    }

    /// Codes one bit; `p1` = P(bit = 1), 1..=65535. `MODE` is a constant so that hot
    /// loops are compiled once per mode.
    #[inline(always)]
    pub(crate) fn bit_m<const MODE: u8>(&mut self, p1: u32, bit: u32) -> u32 {
        if MODE == DRY {
            self.cost += bit_cost(p1, bit) as u64;
            return bit;
        }
        let bound = (self.range >> 16) * p1 as u64;
        if MODE == DEC {
            let bit = self.code < bound;
            if bit {
                self.range = bound;
            } else {
                self.code -= bound;
                self.range -= bound;
            }
            if self.range < 1 << 32 {
                self.range <<= 32;
                self.code = self.code << 32 | self.next32() as u64;
            }
            return bit as u32;
        }
        if bit != 0 {
            self.range = bound;
        } else {
            self.low = self.low.wrapping_add(bound);
            self.range -= bound;
            if self.low < bound {
                self.carry();
            }
        }
        if self.range < 1 << 32 {
            self.flush32();
        }
        bit
    }
    #[inline]
    pub(crate) fn bit(&mut self, p1: u32, bit: u32) -> u32 {
        match self.mode {
            ENC => self.bit_m::<ENC>(p1, bit),
            DEC => self.bit_m::<DEC>(p1, bit),
            _ => self.bit_m::<DRY>(p1, bit),
        }
    }
    /// `n <= 32` raw bits, high first.
    pub(crate) fn bits(&mut self, n: u32, v: u32) -> u32 {
        (0..n).rev().fold(0, |r, i| r << 1 | self.bit(32768, v >> i & 1))
    }
    #[inline]
    pub(crate) fn prob(&mut self, p: &mut Prob, bit: bool) -> bool {
        let p1 = ((p.fast as u32 + p.slow as u32) >> 1).clamp(32, 65535 - 32);
        let bit = self.bit(p1, bit as u32) != 0;
        if bit {
            p.fast += (65535 - p.fast) >> 5;
            p.slow += (65535 - p.slow) >> 8;
        } else {
            p.fast -= p.fast >> 5;
            p.slow -= p.slow >> 8;
        }
        bit
    }
    /// An `nbits` wide number, most significant bit first; `p` has `1 << nbits` entries.
    pub(crate) fn tree(&mut self, p: &mut [Prob], nbits: u32, v: u32) -> u32 {
        let mut r = 1usize;
        for b in (0..nbits).rev() {
            r = r * 2 + self.prob(&mut p[r], v >> b & 1 != 0) as usize;
        }
        r as u32 - (1 << nbits)
    }
    /// A number of unknown size, `v < 2^32 - 1`: Elias-gamma style, adaptive.
    pub(crate) fn num(&mut self, m: &mut NumModel, v: u32) -> u32 {
        let u = v.wrapping_add(1);
        let n = ilog2(u);
        let mut i = 0;
        while i < 31 && self.prob(&mut m.len[i as usize], n > i) {
            i += 1;
        }
        let mut r = 1u32;
        for j in (0..i).rev() {
            let b = u >> j & 1;
            let b = if j == i - 1 { self.prob(&mut m.top[i as usize], b != 0) as u32 } else { self.bit(32768, b) };
            r = r << 1 | b;
        }
        r - 1
    }
}

/// Adaptive bit: average of a fast and a slow estimate.
#[derive(Clone, Copy)]
pub(crate) struct Prob {
    pub(crate) fast: u16,
    pub(crate) slow: u16,
}
impl Prob {
    pub(crate) const INIT: Prob = Prob { fast: 32768, slow: 32768 };
}

#[derive(Clone)]
pub(crate) struct NumModel {
    len: [Prob; 40],
    top: [Prob; 40],
}
impl NumModel {
    pub(crate) const INIT: NumModel = NumModel { len: [Prob::INIT; 40], top: [Prob::INIT; 40] };
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn checksums() {
        assert_eq!(crc32(b"123456789"), 0xCBF4_3926);
        assert_eq!(adler32(b"Wikipedia"), 0x11E6_0398);
        assert_eq!(xxh64(b""), 0xEF46_DB37_51D8_E999);
        assert_eq!(xxh64(b"abc"), 0x44BC_2CF5_AD77_0999);
        let long: Vec<u8> = (0..101u32).map(|i| (i * 7) as u8).collect();
        let step = |c: u32| if c & 1 != 0 { c >> 1 ^ 0xEDB8_8320 } else { c >> 1 };
        assert_eq!(crc32(&long), !long.iter().fold(!0u32, |c, &x| (0..8).fold(c ^ x as u32, |c, _| step(c))));
    }

    #[test]
    fn tables() {
        assert_eq!((STRETCH[0], STRETCH[2047], STRETCH[2048], STRETCH[4095]), (-2307, 0, 0, 2307));
        assert_eq!(squash14(0), 32768);
        assert_eq!(squash14(-SQ_MAX - 9), squash14(-SQ_MAX));
        assert_eq!(COST[2048] >> 6, 1023);
        assert!((0..4095).all(|i| STRETCH[i] <= STRETCH[i + 1] && COST[i] >= COST[i + 1]));
    }

    #[test]
    fn coder_roundtrip() {
        let mut m = NumModel::INIT;
        let mut p = [Prob::INIT; 256];
        let mut c = Rc::encoder();
        let values: Vec<u32> = (0..5000u32).map(|i| (i.wrapping_mul(0x9E37_79B1) >> (i % 32)).min(u32::MAX - 1)).collect();
        for &v in &values {
            c.num(&mut m, v);
            c.tree(&mut p, 8, v & 255);
            c.bits(5, v & 31);
        }
        let out = c.finish();
        let (mut m, mut p, mut c) = (NumModel::INIT, [Prob::INIT; 256], Rc::decoder(&out));
        for &v in &values {
            assert_eq!((c.num(&mut m, 0), c.tree(&mut p, 8, 0), c.bits(5, 0)), (v, v & 255, v & 31));
        }
        assert!(!c.bad);
        // reading on must be noticed
        for _ in 0..200 {
            c.bits(32, 0);
        }
        assert!(c.bad && c.check().is_err());
    }

    #[test]
    fn matches_and_history() {
        let s = b"abcdefghijklmnopabcdefghijklmnoX";
        assert_eq!(match_len(s, 0, 16, 16), 15);
        assert_eq!(match_len(s, 0, 16, 9), 9);
        assert_eq!(last8(s, 3), 0x61_6263);
        assert_eq!(last8(s, 9), 0x6263_6465_6667_6869);
    }
}
