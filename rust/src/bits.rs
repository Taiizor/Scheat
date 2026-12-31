//! Bit-level readers and writers for the formats Scheat takes apart: least
//! significant bit first (deflate, GIF).

use crate::common::{Fail, Res, le32};

#[derive(Clone, Copy)]
pub(crate) struct BitR<'a> {
    pub(crate) b: &'a [u8],
    /// In bits.
    pub(crate) pos: usize,
    pub(crate) bad: bool,
}
impl<'a> BitR<'a> {
    pub(crate) fn new(b: &'a [u8], pos: usize) -> Self {
        BitR { b, pos, bad: false }
    }
    /// `k <= 16`. Zeros follow the end.
    #[inline(always)]
    pub(crate) fn peek(&self, k: u32) -> u32 {
        let i = self.pos >> 3;
        let v = if i + 4 <= self.b.len() { le32(self.b, i) } else { self.tail(i) };
        v >> (self.pos & 7) & ((1 << k) - 1)
    }
    #[cold]
    fn tail(&self, i: usize) -> u32 {
        self.b.get(i..).map_or(0, |t| t.iter().rev().fold(0, |v, &x| v << 8 | x as u32))
    }
    #[inline(always)]
    pub(crate) fn get(&mut self, k: u32) -> u32 {
        let v = self.peek(k);
        self.pos += k as usize;
        if self.pos > self.b.len() * 8 {
            self.bad = true;
        }
        v
    }
}

/// Collects rebuilt data in a buffer of fixed size: damaged input cannot make it grow.
pub(crate) struct Out<'a> {
    b: &'a mut [u8],
    n: usize,
    over: bool,
}
impl<'a> Out<'a> {
    pub(crate) fn new(b: &'a mut [u8]) -> Self {
        Out { b, n: 0, over: false }
    }
    pub(crate) fn len(&self) -> usize {
        self.n
    }
    #[inline(always)]
    pub(crate) fn push(&mut self, v: u8) {
        if let Some(x) = self.b.get_mut(self.n) {
            *x = v;
            self.n += 1;
        } else {
            self.over = true;
        }
    }
    pub(crate) fn put(&mut self, v: &[u8]) {
        if let Some(x) = self.b.get_mut(self.n..self.n + v.len()) {
            x.copy_from_slice(v);
            self.n += v.len();
        } else {
            self.over = true;
        }
    }
    /// Lets `f` write to the free part of the buffer; it returns the number of bytes.
    pub(crate) fn append(&mut self, f: impl FnOnce(&mut [u8]) -> Res<usize>) -> Res<()> {
        self.n += f(&mut self.b[self.n..])?;
        Ok(())
    }
    /// Did something not fit? Then the content is incomplete.
    pub(crate) fn check(&self) -> Res<()> {
        if self.over { Err(Fail::Corrupt) } else { Ok(()) }
    }
    pub(crate) fn data(&self) -> &[u8] {
        &self.b[..self.n]
    }
    /// Divides everything from `from` on into pieces of `piece` bytes with room for
    /// `before` and `after` bytes around each. Calls `f` for every piece with its room.
    pub(crate) fn spread(&mut self, from: usize, piece: usize, before: usize, after: usize, f: impl Fn(&mut [u8])) -> Res<()> {
        let n = self.n - from;
        let (count, step) = (n.div_ceil(piece), piece + before + after);
        let end = (before + after).checked_mul(count).and_then(|x| x.checked_add(self.n)).filter(|&x| x <= self.b.len());
        self.n = end.ok_or(Fail::Corrupt)?;
        for i in (0..count).rev() {
            let (a, l) = (from + i * piece, piece.min(n - i * piece));
            let to = from + i * step;
            self.b.copy_within(a..a + l, to + before);
            f(&mut self.b[to..to + before + l + after]);
        }
        Ok(())
    }
}

pub(crate) struct BitW<'a> {
    pub(crate) out: Out<'a>,
    acc: u64,
    /// Bits waiting in `acc`.
    n: u32,
}
impl<'a> BitW<'a> {
    pub(crate) fn new(b: &'a mut [u8]) -> Self {
        BitW { out: Out::new(b), acc: 0, n: 0 }
    }
    /// `k <= 32`, `v < 2^k`.
    #[inline(always)]
    pub(crate) fn put(&mut self, v: u32, k: u32) {
        self.acc |= (v as u64) << self.n;
        self.n += k;
        while self.n >= 8 {
            self.out.push(self.acc as u8);
            self.acc >>= 8;
            self.n -= 8;
        }
    }
    /// Bits written so far.
    pub(crate) fn bits(&self) -> usize {
        self.out.len() * 8 + self.n as usize
    }
    pub(crate) fn align(&mut self) {
        if self.n > 0 {
            self.put(0, 8 - self.n);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn output_is_limited() {
        let mut b = [0; 12];
        let mut w = BitW::new(&mut b);
        w.put(0x1ff, 9);
        w.put(2, 3);
        w.align();
        w.out.put(b"abcde");
        assert_eq!(w.out.data(), b"\xff\x05abcde");
        w.out.spread(2, 2, 1, 0, |p| p[0] = p.len() as u8).unwrap();
        assert_eq!(w.out.data(), b"\xff\x05\x03ab\x03cd\x02e");
        assert!(w.out.spread(0, 1, 1, 0, |_| ()).is_err());
        let mut o = Out::new(&mut b[..3]);
        o.put(b"ab");
        o.put(b"cd");
        assert!(o.check().is_err() && o.data() == b"ab");
        o.push(b'c');
        o.push(b'd');
        assert!(o.check().is_err() && o.data() == b"abc");
    }
}
