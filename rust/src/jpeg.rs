//! JPEG: entropy decoding, coefficient model, exact re-encoding.
//!
//! Undoes the Huffman coding, models the DCT coefficients, and rebuilds the file bit
//! for bit. Baseline, extended and progressive Huffman JPEGs with 8 bits per sample
//! are supported. The coefficient model builds on ideas from PackJPG and Lepton:
//! neighbouring blocks predict magnitudes, and pixels should continue across block
//! edges.

use crate::bits::Out;
use crate::common::*;

/// Zigzag -> natural order (row * 8 + column).
static ZZ: [u8; 64] = [
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29,
    22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
];
#[inline(always)]
fn zz(k: usize) -> usize {
    ZZ[k] as usize & 63
}

/// The coefficients of one 8x8 block in natural order.
type Block = [i16; 64];

#[derive(Clone, Copy)]
struct Huff {
    bits: [u8; 17],
    val: [u8; 256],
    code: [u16; 256],
    size: [u8; 256],
    ok: bool,
    maxcode: [i32; 17],
    delta: [i32; 17],
}
#[derive(Default)]
struct Comp {
    id: u8,
    h: u32,
    v: u32,
    tq: usize,
    /// `bw` x `bh` blocks stored, `rw` x `rh` real.
    bw: u32,
    bh: u32,
    rw: u32,
    rh: u32,
    coef: Vec<Block>,
}
#[derive(Clone, Copy, Default)]
struct Scan {
    n: usize,
    ci: [usize; 4],
    td: [usize; 4],
    ta: [usize; 4],
    ss: usize,
    se: usize,
    ah: u32,
    al: u32,
}
const MAX_SCANS: u32 = 200;

/// Everything but the pictures themselves; read-only during a scan.
struct Tables {
    dc: [Huff; 4],
    ac: [Huff; 4],
    prog: bool,
    /// Restart interval in MCUs.
    ri: u32,
}
pub(crate) struct Jpeg {
    t: Box<Tables>,
    nc: usize,
    /// Fill bit before markers.
    pub(crate) pad: u8,
    /// Memory for the coefficients.
    pub(crate) coef_bytes: u64,
    max_coef: u64,
    mcux: u32,
    mcuy: u32,
    c: [Comp; 4],
    /// Natural order.
    q: [[u16; 64]; 4],
}

// ---------- entropy coded segments ----------

struct BitReader<'a> {
    b: &'a [u8],
    pos: usize,
    acc: u32,
    cnt: i32,
    /// Zero bytes invented at a marker or the end; more than 16: give up.
    bad: i32,
    /// Fill bit, if seen.
    pad: Option<u8>,
}
impl BitReader<'_> {
    fn fill(&mut self) {
        while self.cnt <= 24 {
            let mut v = 0;
            match self.b.get(self.pos) {
                Some(&x) if x != 0xff => {
                    v = x as u32;
                    self.pos += 1;
                }
                Some(_) if self.b.get(self.pos + 1) == Some(&0) => {
                    v = 0xff;
                    self.pos += 2;
                }
                _ => {
                    // a marker or the end: feed zeros, notice later
                    self.bad += 1;
                    if self.bad > 16 {
                        return;
                    }
                }
            }
            self.acc |= v << (24 - self.cnt);
            self.cnt += 8;
        }
    }
    #[inline(always)]
    fn skip(&mut self, k: u32) {
        self.acc <<= k;
        self.cnt -= k as i32;
        if self.cnt < 0 {
            self.cnt = 0;
            self.bad = 99;
        }
    }
    /// `k <= 16`.
    #[inline(always)]
    fn get(&mut self, k: u32) -> u32 {
        if k == 0 {
            return 0;
        }
        if self.cnt < k as i32 {
            self.fill();
        }
        let v = self.acc >> (32 - k);
        self.skip(k);
        v
    }
    #[inline(always)]
    fn symbol(&mut self, h: &Huff) -> usize {
        if self.cnt < 16 {
            self.fill();
        }
        for l in 1..=16u32 {
            let code = (self.acc >> (32 - l)) as i32;
            if code <= h.maxcode[l as usize] {
                self.skip(l);
                return h.val[(code + h.delta[l as usize]) as usize & 255] as usize;
            }
        }
        self.bad = 99;
        0
    }
    /// Leave the entropy coded data: the unread bits must be padding. False on trouble.
    fn align(&mut self) -> bool {
        let over = if self.bad > 16 { 99 } else { self.bad }; // bytes invented by fill()
        let mut left = self.cnt - over * 8;
        if left < 0 {
            return false;
        }
        while left >= 8 {
            // give back whole bytes
            self.pos -= if self.pos >= 2 && self.b[self.pos - 1] == 0 && self.b[self.pos - 2] == 0xff { 2 } else { 1 };
            left -= 8;
        }
        if left > 0 {
            let v = self.acc >> (32 - left);
            if v != 0 && v != (1 << left) - 1 {
                return false;
            }
            let p = (v != 0) as u8;
            if self.pad.is_some_and(|q| q != p) {
                return false;
            }
            self.pad = Some(p);
        }
        self.acc = 0;
        self.cnt = 0;
        self.bad = 0;
        true
    }
}

struct BitWriter<'a, 'b> {
    out: &'a mut Out<'b>,
    acc: u64,
    cnt: u32,
}
impl BitWriter<'_, '_> {
    /// The lowest `k <= 32` bits of `v`.
    #[inline(always)]
    fn put(&mut self, v: u32, k: u32) {
        self.acc = self.acc << k | v as u64 & ((1 << k) - 1);
        self.cnt += k;
        while self.cnt >= 8 {
            let x = (self.acc >> (self.cnt - 8)) as u8;
            self.out.push(x);
            if x == 255 {
                self.out.push(0);
            }
            self.cnt -= 8;
        }
    }
    fn align(&mut self, pad: u8) {
        if self.cnt > 0 {
            self.put(if pad != 0 { 255 } else { 0 }, 8 - self.cnt);
        }
    }
    #[inline(always)]
    fn symbol(&mut self, h: &Huff, sym: usize) -> Res<()> {
        let size = h.size[sym & 255];
        if size == 0 {
            return Err(Fail::Corrupt);
        }
        self.put(h.code[sym & 255] as u32, size as u32);
        Ok(())
    }
}

impl Huff {
    const EMPTY: Huff = Huff { bits: [0; 17], val: [0; 256], code: [0; 256], size: [0; 256], ok: false, maxcode: [0; 17], delta: [0; 17] };
    fn build(&mut self) -> bool {
        let (mut k, mut code) = (0usize, 0i32);
        self.size = [0; 256];
        for l in 1..=16 {
            self.delta[l] = k as i32 - code;
            for _ in 0..self.bits[l] {
                let v = self.val[k] as usize;
                if self.size[v] != 0 {
                    return false; // a symbol with two codes could not be rebuilt
                }
                self.code[v] = code as u16;
                self.size[v] = l as u8;
                k += 1;
                code += 1;
            }
            self.maxcode[l] = if self.bits[l] != 0 { code - 1 } else { -1 };
            if code > 1 << l {
                return false;
            }
            code <<= 1;
        }
        self.ok = true;
        true
    }
}
#[inline(always)]
fn extend(v: u32, s: u32) -> i32 {
    if s != 0 && v < 1 << (s - 1) { v as i32 - (1 << s) + 1 } else { v as i32 }
}
#[inline(always)]
fn bitlen(v: u32) -> u32 {
    32 - v.leading_zeros()
}

// ---------- scans ----------

/// Reads the entropy coded data of one scan.
struct ReadPass<'a, 'b> {
    t: &'a Tables,
    s: &'a Scan,
    r: &'a mut BitReader<'b>,
    pred: [i32; 4],
    eobrun: u32,
}
/// Writes the entropy coded data of one scan.
struct WritePass<'a, 'b, 'c> {
    t: &'a Tables,
    s: &'a Scan,
    w: &'a mut BitWriter<'b, 'c>,
    pad: u8,
    pred: [i32; 4],
    /// Pending end-of-band run and correction bits.
    eobrun: u32,
    corr: Vec<u8>,
}
trait Pass {
    /// `Ok(false)`: the data is not valid.
    fn block(&mut self, k: usize, b: &mut Block) -> Res<bool>;
    /// The `n`-th restart marker is due.
    fn restart(&mut self, n: u8) -> Res<bool>;
    fn finish(&mut self) -> Res<bool>;
}

impl ReadPass<'_, '_> {
    fn dc(&mut self, k: usize, b: &mut Block) -> bool {
        let s = self.s;
        if s.ah != 0 {
            if self.r.get(1) != 0 {
                b[0] |= 1 << s.al;
            }
            return true;
        }
        let t = self.r.symbol(&self.t.dc[s.td[k]]) as u32;
        if t > 15 {
            return false;
        }
        self.pred[k] += extend(self.r.get(t), t);
        let v = self.pred[k] as i64 * (1 << s.al);
        if !(-32768..=32767).contains(&v) {
            return false;
        }
        b[0] = v as i16;
        true
    }
    /// Sequential, or first pass of a band.
    fn ac(&mut self, h: &Huff, b: &mut Block) -> bool {
        let s = self.s;
        if self.eobrun != 0 {
            self.eobrun -= 1;
            return true;
        }
        let mut k = s.ss.max(1);
        while k <= s.se {
            let rs = self.r.symbol(h);
            let (run, z) = (rs >> 4, rs as u32 & 15);
            if z == 0 {
                if run == 15 {
                    k += 16;
                    continue;
                }
                if run != 0 && !self.t.prog {
                    return false;
                }
                self.eobrun = (1 << run) - 1 + self.r.get(run as u32);
                break;
            }
            k += run;
            if k > s.se {
                return false;
            }
            let v = extend(self.r.get(z), z) as i64 * (1 << s.al);
            if !(-32767..=32767).contains(&v) {
                return false;
            }
            b[zz(k)] = v as i16;
            k += 1;
        }
        true
    }
    fn refine(&mut self, h: &Huff, b: &mut Block) -> bool {
        let s = self.s;
        let p1 = 1i16 << s.al;
        let mut k = s.ss;
        let correct = |r: &mut BitReader, q: &mut i16| {
            if r.get(1) != 0 && q.unsigned_abs() & p1 as u16 == 0 {
                *q = q.wrapping_add(if *q >= 0 { p1 } else { -p1 });
            }
        };
        if self.eobrun == 0 {
            while k <= s.se {
                let rs = self.r.symbol(h);
                let (mut run, z) = (rs >> 4, rs & 15);
                let mut v = 0;
                if z != 0 {
                    if z != 1 {
                        return false;
                    }
                    v = if self.r.get(1) != 0 { p1 } else { -p1 };
                } else if run != 15 {
                    self.eobrun = (1 << run) + self.r.get(run as u32);
                    break;
                }
                while k <= s.se {
                    let x = &mut b[zz(k)];
                    if *x != 0 {
                        correct(self.r, x);
                    } else if run == 0 {
                        break;
                    } else {
                        run -= 1;
                    }
                    k += 1;
                }
                if z != 0 {
                    if k > s.se {
                        return false;
                    }
                    b[zz(k)] = v;
                }
                if self.r.bad > 16 {
                    return false;
                }
                k += 1;
            }
        }
        if self.eobrun != 0 {
            while k <= s.se {
                let x = &mut b[zz(k)];
                if *x != 0 {
                    correct(self.r, x);
                }
                k += 1;
            }
            self.eobrun -= 1;
        }
        true
    }
}
impl Pass for ReadPass<'_, '_> {
    #[inline]
    fn block(&mut self, k: usize, b: &mut Block) -> Res<bool> {
        let (s, t) = (self.s, self.t);
        if s.ss == 0 && !self.dc(k, b) {
            return Ok(false);
        }
        let h = &t.ac[s.ta[k]];
        if s.se != 0 && !(if s.ah != 0 { self.refine(h, b) } else { self.ac(h, b) }) {
            return Ok(false);
        }
        Ok(self.r.bad <= 16)
    }
    fn restart(&mut self, n: u8) -> Res<bool> {
        if self.eobrun != 0 || !self.r.align() || !has(self.r.b, self.r.pos, &[0xff, 0xd0 + n]) {
            return Ok(false);
        }
        self.r.pos += 2;
        self.pred = [0; 4];
        Ok(true)
    }
    fn finish(&mut self) -> Res<bool> {
        Ok(self.eobrun == 0 && self.r.align())
    }
}

impl WritePass<'_, '_, '_> {
    fn dc(&mut self, k: usize, b: &Block) -> Res<()> {
        let s = self.s;
        let v = b[0] as i32 >> s.al;
        if s.ah != 0 {
            self.w.put(v as u32 & 1, 1);
            return Ok(());
        }
        let d = v - self.pred[k];
        self.pred[k] = v;
        let t = bitlen(d.unsigned_abs());
        if t > 16 {
            return Err(Fail::Corrupt);
        }
        self.w.symbol(&self.t.dc[s.td[k]], t as usize)?;
        self.w.put(if d < 0 { d - 1 } else { d } as u32, t);
        Ok(())
    }
    fn flush_eob(&mut self, h: &Huff) -> Res<()> {
        if self.eobrun != 0 {
            let n = bitlen(self.eobrun) - 1;
            self.w.symbol(h, (n as usize) << 4)?;
            self.w.put(self.eobrun, n);
            self.eobrun = 0;
        }
        for &x in &self.corr {
            self.w.put(x as u32, 1);
        }
        self.corr.clear();
        Ok(())
    }
    fn ac(&mut self, h: &Huff, b: &Block) -> Res<()> {
        let s = self.s;
        let mut run = 0usize;
        for k in s.ss.max(1)..=s.se {
            let v = b[zz(k)];
            let m = v.unsigned_abs() as u32 >> s.al;
            if m == 0 {
                run += 1;
                continue;
            }
            if self.t.prog {
                self.flush_eob(h)?;
            }
            while run > 15 {
                self.w.symbol(h, 0xf0)?;
                run -= 16;
            }
            let t = bitlen(m);
            self.w.symbol(h, run << 4 | (t as usize & 15))?;
            self.w.put(if v < 0 { !m } else { m }, t);
            run = 0;
        }
        if run == 0 {
            return Ok(());
        }
        if !self.t.prog {
            return self.w.symbol(h, 0);
        }
        self.eobrun += 1;
        if self.eobrun == 0x7fff { self.flush_eob(h) } else { Ok(()) }
    }
    fn refine(&mut self, h: &Huff, b: &Block) -> Res<()> {
        let s = self.s;
        let mag = |k: usize| b[zz(k)].unsigned_abs() as u32 >> s.al;
        let last = (s.ss..=s.se).rev().find(|&k| mag(k) == 1).unwrap_or(0);
        let mut run = 0usize;
        let (mut own, mut nb) = ([0u8; 64], 0);
        for k in s.ss..=s.se {
            let m = mag(k);
            if m == 0 {
                run += 1;
                continue;
            }
            while run > 15 && k <= last {
                self.flush_eob(h)?;
                self.w.symbol(h, 0xf0)?;
                run -= 16;
                for &x in &own[..nb] {
                    self.w.put(x as u32, 1);
                }
                nb = 0;
            }
            if m > 1 {
                own[nb] = m as u8 & 1;
                nb += 1;
                continue;
            }
            self.flush_eob(h)?;
            self.w.symbol(h, run << 4 | 1)?;
            self.w.put((b[zz(k)] >= 0) as u32, 1);
            for &x in &own[..nb] {
                self.w.put(x as u32, 1);
            }
            nb = 0;
            run = 0;
        }
        if run != 0 || nb != 0 {
            self.corr.extend_from_slice(&own[..nb]);
            self.eobrun += 1;
            if self.eobrun == 0x7fff || self.corr.len() > 937 {
                return self.flush_eob(h); // limits of libjpeg
            }
        }
        Ok(())
    }
}
impl Pass for WritePass<'_, '_, '_> {
    #[inline]
    fn block(&mut self, k: usize, b: &mut Block) -> Res<bool> {
        let (s, t) = (self.s, self.t);
        if s.ss == 0 {
            self.dc(k, b)?;
        }
        if s.se != 0 {
            let h = &t.ac[s.ta[k]];
            if s.ah != 0 {
                self.refine(h, b)?;
            } else {
                self.ac(h, b)?;
            }
        }
        self.w.out.check()?;
        Ok(true)
    }
    fn restart(&mut self, n: u8) -> Res<bool> {
        self.finish()?;
        self.w.out.put(&[0xff, 0xd0 + n]);
        self.eobrun = 0;
        self.pred = [0; 4];
        Ok(true)
    }
    fn finish(&mut self) -> Res<bool> {
        if self.s.se != 0 {
            let t = self.t;
            self.flush_eob(&t.ac[self.s.ta[0]])?;
        }
        self.w.align(self.pad);
        Ok(true)
    }
}

/// Runs `p` over all blocks of a scan.
fn run_scan(c: &mut [Comp; 4], mcux: u32, mcuy: u32, ri: u32, s: &Scan, p: &mut impl Pass) -> Res<bool> {
    let (mut left, mut rst) = (ri, 0);
    // called before every MCU
    let mut restart = |p: &mut dyn Pass| -> Res<bool> {
        if ri == 0 {
            return Ok(true);
        }
        if left > 0 {
            left -= 1;
            return Ok(true);
        }
        left = ri - 1;
        let ok = p.restart(rst)?;
        rst = (rst + 1) & 7;
        Ok(ok)
    };
    if s.n == 1 {
        let c = &mut c[s.ci[0]];
        for row in c.coef.chunks_exact_mut(c.bw as usize).take(c.rh as usize) {
            for b in &mut row[..c.rw as usize] {
                if !restart(p)? || !p.block(0, b)? {
                    return Ok(false);
                }
            }
        }
    } else {
        for my in 0..mcuy {
            for mx in 0..mcux {
                if !restart(p)? {
                    return Ok(false);
                }
                for (k, &ci) in s.ci[..s.n].iter().enumerate() {
                    let c = &mut c[ci];
                    for v in 0..c.v {
                        for h in 0..c.h {
                            let at = (my * c.v + v) as usize * c.bw as usize + (mx * c.h + h) as usize;
                            if !p.block(k, &mut c.coef[at])? {
                                return Ok(false);
                            }
                        }
                    }
                }
            }
        }
    }
    p.finish()
}

// ---------- markers ----------

enum Segment {
    Unsupported,
    Fine,
    Scan(Scan),
}

impl Jpeg {
    fn new(max_coef: u64) -> Jpeg {
        Jpeg {
            t: Box::new(Tables { dc: [Huff::EMPTY; 4], ac: [Huff::EMPTY; 4], prog: false, ri: 0 }),
            nc: 0,
            pad: 0,
            coef_bytes: 0,
            max_coef,
            mcux: 0,
            mcuy: 0,
            c: Default::default(),
            q: [[0; 64]; 4],
        }
    }

    /// Handles one marker segment (`b`: its content without the length).
    /// `org`: size of the JPEG, or of the data it may end in.
    fn segment(&mut self, marker: u8, b: &[u8], org: usize) -> Res<Segment> {
        const NO: Res<Segment> = Ok(Segment::Unsupported);
        let n = b.len();
        match marker {
            0xdb => {
                let mut i = 0;
                while i < n {
                    let (t, wide) = (b[i] as usize & 15, b[i] >> 4);
                    i += 1;
                    let size = if wide != 0 { 128 } else { 64 };
                    if t > 3 || wide > 1 || i + size > n {
                        return NO;
                    }
                    for k in 0..64 {
                        self.q[t][zz(k)] = if wide != 0 { be16(b, i + 2 * k) as u16 } else { b[i + k] as u16 };
                    }
                    i += size;
                }
            }
            0xc4 => {
                let mut i = 0;
                while i < n {
                    let (t, class) = (b[i] as usize & 15, b[i] >> 4);
                    if t > 3 || class > 1 || i + 17 > n {
                        return NO;
                    }
                    let h = if class != 0 { &mut self.t.ac[t] } else { &mut self.t.dc[t] };
                    h.bits[1..].copy_from_slice(&b[i + 1..i + 17]);
                    let total: usize = h.bits.iter().map(|&x| x as usize).sum();
                    i += 17;
                    if total > 256 || i + total > n {
                        return NO;
                    }
                    h.val = [0; 256];
                    h.val[..total].copy_from_slice(&b[i..i + total]);
                    i += total;
                    if !h.build() {
                        return NO;
                    }
                }
            }
            0xdd => {
                if n != 2 {
                    return NO;
                }
                self.t.ri = be16(b, 0);
            }
            0xc0..=0xc2 => {
                if self.nc != 0 || n < 6 || b[0] != 8 {
                    return NO;
                }
                self.t.prog = marker == 0xc2;
                let (h, w, nc) = (be16(b, 1), be16(b, 3), b[5] as usize);
                if w == 0 || h == 0 || !(1..=4).contains(&nc) || n != 6 + 3 * nc {
                    return NO;
                }
                let (mut hmax, mut vmax) = (1, 1);
                for (c, b) in self.c.iter_mut().zip(b[6..].chunks_exact(3)) {
                    (c.id, c.h, c.v, c.tq) = (b[0], b[1] as u32 >> 4, b[1] as u32 & 15, b[2] as usize);
                    if !(1..=4).contains(&c.h) || !(1..=4).contains(&c.v) || c.tq > 3 {
                        return NO;
                    }
                    hmax = c.h.max(hmax);
                    vmax = c.v.max(vmax);
                }
                self.mcux = w.div_ceil(8 * hmax);
                self.mcuy = h.div_ceil(8 * vmax);
                let mut blocks = 0;
                for c in &mut self.c[..nc] {
                    c.bw = self.mcux * c.h;
                    c.bh = self.mcuy * c.v;
                    c.rw = (w * c.h).div_ceil(hmax).div_ceil(8);
                    c.rh = (h * c.v).div_ceil(vmax).div_ceil(8);
                    blocks += c.bw as u64 * c.bh as u64;
                }
                // fewer than two bits per block are not plausible; this bounds the decoder's memory and time
                if blocks * 128 > org as u64 * 512 + (1 << 20) || blocks * 128 > self.max_coef {
                    return NO;
                }
                self.coef_bytes = blocks * 128;
                for c in &mut self.c[..nc] {
                    c.coef = zeroed_blocks(c.bw as usize * c.bh as usize)?;
                }
                self.nc = nc;
            }
            0xda => {
                if self.nc == 0 || n < 6 || !(1..=4).contains(&b[0]) || n != 4 + 2 * b[0] as usize {
                    return NO;
                }
                let mut s = Scan { n: b[0] as usize, ..Default::default() };
                let mut units = 0;
                for i in 0..s.n {
                    let Some(k) = self.c[..self.nc].iter().position(|c| c.id == b[1 + 2 * i]) else { return NO };
                    if s.ci[..i].contains(&k) {
                        return NO;
                    }
                    s.ci[i] = k;
                    s.td[i] = b[2 + 2 * i] as usize >> 4;
                    s.ta[i] = b[2 + 2 * i] as usize & 15;
                    if s.td[i] > 3 || s.ta[i] > 3 {
                        return NO;
                    }
                    units += self.c[k].h * self.c[k].v;
                }
                if s.n > 1 && units > 10 {
                    return NO;
                }
                let t = &b[1 + 2 * s.n..];
                (s.ss, s.se, s.ah, s.al) = (t[0] as usize, t[1] as usize, t[2] as u32 >> 4, t[2] as u32 & 15);
                if !self.t.prog {
                    if s.ss != 0 || s.se != 63 || s.ah != 0 || s.al != 0 {
                        return NO;
                    }
                } else if s.ss > s.se || s.se > 63 || s.al > 13 || (s.ah != 0 && s.ah != s.al + 1) || (s.ss == 0 && s.se != 0) || (s.ss != 0 && s.n > 1) {
                    return NO;
                }
                for i in 0..s.n {
                    if (s.ss == 0 && s.ah == 0 && !self.t.dc[s.td[i]].ok) || (s.se != 0 && !self.t.ac[s.ta[i]].ok) {
                        return NO;
                    }
                }
                return Ok(Segment::Scan(s));
            }
            // other SOF types: lossless, hierarchical, arithmetic coding; DNL
            ..0xc0 | 0xc3..=0xcf | 0xdc => return NO,
            _ => {}
        }
        Ok(Segment::Fine)
    }

    /// Walks the header bytes; writes the whole file if `out` is given.
    fn walk(&mut self, b: &[u8], org: usize, mut out: Option<&mut Out>) -> Res<()> {
        let n = b.len();
        let (mut p, mut scans) = (2, 0);
        if n < 4 {
            return Err(Fail::Corrupt);
        }
        if let Some(out) = &mut out {
            out.put(&b[..2]);
        }
        loop {
            if p + 2 > n || b[p] != 0xff {
                return Err(Fail::Corrupt);
            }
            let m = b[p + 1];
            if m == 0xd9 {
                if p + 2 != n {
                    return Err(Fail::Corrupt);
                }
                if let Some(out) = &mut out {
                    out.put(&b[p..]);
                }
                return Ok(());
            }
            if p + 4 > n {
                return Err(Fail::Corrupt);
            }
            let l = be16(b, p + 2) as usize;
            if l < 2 || p + 2 + l > n {
                return Err(Fail::Corrupt);
            }
            let is_sof = (0xc0..=0xc2).contains(&m);
            let r = if out.is_some() && is_sof { Segment::Fine } else { self.segment(m, &b[p + 4..p + 2 + l], org)? };
            if let Some(out) = &mut out {
                out.put(&b[p..p + 2 + l]);
            }
            p += 2 + l;
            match r {
                Segment::Unsupported => return Err(Fail::Corrupt),
                Segment::Fine => {}
                Segment::Scan(s) => {
                    scans += 1;
                    if scans > MAX_SCANS {
                        return Err(Fail::Corrupt);
                    }
                    if let Some(out) = &mut out {
                        let mut w = BitWriter { out, acc: 0, cnt: 0 };
                        let mut pass = WritePass { t: &self.t, s: &s, w: &mut w, pad: self.pad, pred: [0; 4], eobrun: 0, corr: Vec::new() };
                        run_scan(&mut self.c, self.mcux, self.mcuy, self.t.ri, &s, &mut pass)?;
                    }
                }
            }
        }
    }

    /// Prepares decoding from the header bytes. `org`: size of the original file,
    /// `max_coef`: limit for the memory of the coefficients.
    pub(crate) fn from_header(head: &[u8], org: usize, pad: u8, max_coef: u64) -> Res<Jpeg> {
        let mut j = Jpeg::new(max_coef);
        j.pad = pad;
        j.walk(head, org, None)?;
        if j.nc == 0 { Err(Fail::Corrupt) } else { Ok(j) }
    }
    /// Writes the original file to the start of `out` and returns its size.
    pub(crate) fn write(&mut self, head: &[u8], out: &mut [u8]) -> Res<usize> {
        // tables may be redefined between scans: replay them from the start
        for h in self.t.dc.iter_mut().chain(&mut self.t.ac) {
            h.ok = false;
        }
        self.t.ri = 0;
        let mut out = Out::new(out);
        self.walk(head, 0, Some(&mut out))?;
        out.check()?;
        Ok(out.len())
    }
}

fn zeroed_blocks(n: usize) -> Res<Vec<Block>> {
    let mut v: Vec<Block> = Vec::new();
    v.try_reserve_exact(n).map_err(|_| Fail::Memory)?;
    v.resize(n, [0; 64]);
    Ok(v)
}

/// Parses the JPEG at the start of `b`. `None`: not one we can rebuild exactly. Otherwise
/// the header bytes (everything but the entropy coded data) come with it. `used`: bytes
/// covered; after a failure how far we got, which lets the caller limit its effort.
pub(crate) fn jpeg_parse(b: &[u8], used: &mut usize) -> Res<Option<(Jpeg, Vec<u8>)>> {
    let n = b.len();
    if n < 4 || !has(b, 0, &[0xff, 0xd8, 0xff]) {
        return Ok(None);
    }
    let mut j = Jpeg::new(1 << 30);
    let (mut pad, mut scans, mut p) = (None, 0, 2);
    let mut head = b[..2].to_vec();
    loop {
        if p + 2 > n || b[p] != 0xff {
            break;
        }
        let m = b[p + 1];
        if m == 0xd9 {
            if scans == 0 {
                break;
            }
            head.extend_from_slice(&b[p..p + 2]);
            j.pad = pad.unwrap_or(1);
            *used = p + 2;
            return Ok(Some((j, head)));
        }
        if m < 0xc0 || (0xd0..=0xd8).contains(&m) || m == 0xff || p + 4 > n {
            break;
        }
        let l = be16(b, p + 2) as usize;
        if l < 2 || p + 2 + l > n {
            break;
        }
        let r = j.segment(m, &b[p + 4..p + 2 + l], n)?;
        if matches!(r, Segment::Unsupported) {
            break;
        }
        head.extend_from_slice(&b[p..p + 2 + l]);
        p += 2 + l;
        if let Segment::Scan(s) = r {
            scans += 1;
            let mut r = BitReader { b, pos: p, acc: 0, cnt: 0, bad: 0, pad };
            let fine = scans <= MAX_SCANS && {
                let mut pass = ReadPass { t: &j.t, s: &s, r: &mut r, pred: [0; 4], eobrun: 0 };
                run_scan(&mut j.c, j.mcux, j.mcuy, j.t.ri, &s, &mut pass)?
            };
            p = r.pos;
            if !fine {
                break;
            }
            pad = r.pad;
        }
    }
    *used = p;
    Ok(None)
}

// ---------- coefficient model ----------

/// Contexts per decision.
const JN: usize = 7;
const JBITS: u32 = 16;
const JSEL: usize = 64;
type Ctx = [u32; JN];

#[derive(Clone, Copy)]
struct Cell {
    p: u16,
    n: u16,
}
struct Model {
    t: Box<[[Cell; 1 << JBITS]; JN]>,
    w: [[i32; JN + 1]; JSEL],
    low: [[Prob; 16]; 16],
}
static RATE: [u16; 33] = [
    32768, 21845, 16384, 13107, 10923, 9362, 8192, 7282, 6554, 5958, 5461, 5041, 4681, 4369, 4096, 3855, 3641, 3449, 3277, 3121, 2979, 2849, 2731, 2621, 2521,
    2427, 2341, 2260, 2185, 2114, 2048, 1986, 700,
];

impl Model {
    fn new() -> Model {
        let mut w = [65536 / 4; JN + 1];
        w[JN] = 0;
        Model { t: boxed([Cell { p: 32768, n: 0 }; 1 << JBITS]), w: [w; JSEL], low: [[Prob::INIT; 16]; 16] }
    }

    fn bit(&mut self, c: &mut Rc, h: &Ctx, node: u32, sel: usize, bit: bool) -> bool {
        let w = &mut self.w[sel & (JSEL - 1)];
        let mut at = [0usize; JN];
        let mut x = [64i32; JN + 1];
        for i in 0..JN {
            at[i] = (h[i].wrapping_add(node.wrapping_mul(0x9E37_79B1)).wrapping_mul(0x2545_F491) >> (32 - JBITS)) as usize;
            let q = self.t[i][at[i]];
            let st = stretch16(q.p);
            x[i] = if q.n > 2 { st } else { st * q.n as i32 >> 2 };
        }
        let mut s = 0;
        for i in 0..=JN {
            s += w[i] * x[i] >> 10;
        }
        let p = squash14(s);
        let bit = c.bit(p.clamp(24, 65512) as u32, bit as u32) != 0;
        let y = if bit { 65535 } else { 0 };
        let e = (y - p) * 700 >> 10;
        for i in 0..=JN {
            w[i] = (w[i] + ((x[i] * e + 8192) >> 14)).clamp(-(1 << 19), 1 << 19);
        }
        for i in 0..JN {
            let q = &mut self.t[i][at[i]];
            q.p = (q.p as i32 + ((y - q.p as i32) * RATE[q.n as usize] as i32 >> 16)) as u16;
            if q.n < 32 {
                q.n += 1;
            }
        }
        bit
    }
    fn tree(&mut self, c: &mut Rc, h: &Ctx, nbits: u32, sel: usize, v: u32) -> u32 {
        let mut r = 1;
        for b in (0..nbits).rev() {
            r = r * 2 + self.bit(c, h, r + 64, sel, v >> b & 1 != 0) as u32;
        }
        r - (1 << nbits)
    }
    /// A signed number, |v| < 65536. `h`, `hs`: contexts for magnitude and sign.
    /// `fam`: decision family (0..=7); each has its own mixer weights.
    fn value(&mut self, c: &mut Rc, h: &Ctx, hs: &Ctx, fam: usize, v: i32) -> i32 {
        let f = fam * 8;
        if !self.bit(c, h, 0, f, v != 0) {
            return 0;
        }
        let neg = self.bit(c, hs, 1, f + 1, v < 0);
        let u = v.unsigned_abs();
        let k = bitlen(u); // number of bits; 0 when decoding
        let mut n = 0u32;
        while n < 15 && self.bit(c, h, 2 + n, f + 2 + n.min(3) as usize, k > n + 1) {
            n += 1;
        }
        let mut r = 1u32;
        for b in (0..n).rev() {
            let bit = u >> b & 1 != 0;
            let bit = if b + 2 >= n {
                self.bit(c, h, 20 + n * 4 + (r & 3), f + 6 + (b + 1 < n) as usize, bit)
            } else {
                c.prob(&mut self.low[n as usize & 15][b as usize & 15], bit)
            };
            r = r * 2 + bit as u32;
        }
        if neg { -(r as i32) } else { r as i32 }
    }
}
/// Context `i`: a hash of four numbers.
#[inline(always)]
fn ctx(h: &mut Ctx, i: usize, a: u32, b: u32, c: u32, d: u32) {
    let v = a.wrapping_mul(0x2F0B_4C47) ^ b;
    let v = v.wrapping_mul(0x3D4D_51CB) ^ c;
    let v = v.wrapping_mul(0x5BD1_E995) ^ d;
    h[i] = v.wrapping_mul(0x2C92_77B5).wrapping_add(i as u32);
}
#[inline(always)]
fn mag(v: impl Into<i32>) -> u32 {
    v.into().unsigned_abs()
}
/// 0 1 2 3 4 5-6 7-9 10-14 15-22 ...
#[inline(always)]
fn bucket(v: u32) -> u32 {
    static LIM: [u32; 14] = [1, 2, 3, 4, 5, 7, 10, 15, 23, 36, 60, 110, 250, 700];
    LIM.iter().take_while(|&&l| v >= l).count() as u32
}
#[inline(always)]
fn sgn(v: impl Into<i32>) -> u32 {
    match v.into() {
        0 => 0,
        1.. => 1,
        _ => 2,
    }
}

/// Pixels should continue across the edge to the block above (or to the left): predicts
/// a coefficient of the first row (column) from the rest of its column (row).
#[inline]
fn edge_predict(b: &Block, nb: &Block, q: &[u16; 64], k: usize, step: usize) -> i32 {
    let mut s = 0i64;
    for i in 1..8 {
        let x = (k + i * step) & 63;
        let n = nb[x] as i64;
        s += (if i & 1 != 0 { -n } else { n } - b[x] as i64) * q[x] as i64;
    }
    (nb[k] as i64 * q[k] as i64 + (s * 181 >> 7)) as i32
}
#[inline]
fn div_round(a: i64, q: u16) -> i32 {
    let q = q as i64;
    (if a >= 0 { (a + q / 2) / q } else { -((-a + q / 2) / q) }) as i32
}

impl Jpeg {
    /// Coefficients <-> arithmetic coder.
    pub(crate) fn code(&mut self, c: &mut Rc) -> Res<()> {
        let mut m = Model::new();
        for i in 0..self.nc {
            let mut coef = std::mem::take(&mut self.c[i].coef);
            // a component with the same layout, coded before, is a good hint (Cb for Cr)
            let other = match i.checked_sub(1).map(|k| &self.c[k]) {
                Some(o) if o.bw == self.c[i].bw && o.bh == self.c[i].bh => Some(&o.coef[..]),
                _ => None,
            };
            let r = code_component(&mut m, c, &mut coef, self.c[i].bw as usize, other, &self.q[self.c[i].tq], i.min(2) as u32);
            self.c[i].coef = coef;
            r?;
        }
        Ok(())
    }
}

fn code_component(m: &mut Model, c: &mut Rc, coef: &mut [Block], bw: usize, other: Option<&[Block]>, q: &[u16; 64], cc: u32) -> Res<()> {
    static ZERO: Block = [0; 64];
    let dec = c.decoding();
    let q = q.map(|x| x.max(1));
    // two rows: interior count, DC error
    let (mut cnt, mut res) = (vec![0u8; bw * 2], vec![0u8; bw * 2]);
    // the 7x7 higher frequencies in zigzag order
    let mut inner = [0usize; 49];
    let mut ni = 0;
    for k in 0..64 {
        if zz(k) >> 3 != 0 && zz(k) & 7 != 0 {
            inner[ni] = zz(k);
            ni += 1;
        }
    }
    let (mut h, mut hs) = ([0; JN], [0; JN]);

    for at in 0..coef.len() {
        c.check()?;
        let (x, up, lt) = (at % bw, at >= bw, at % bw > 0);
        let (done, rest) = coef.split_at_mut(at);
        let b = &mut rest[0];
        let above = if up { &done[at - bw] } else { &ZERO };
        let left = if lt { &done[at - 1] } else { &ZERO };
        let corner = if up && lt { &done[at - bw - 1] } else { &ZERO };
        let o = other.map_or(&ZERO, |o| &o[at]);
        let (now, old) = if at / bw & 1 == 0 { (0, bw) } else { (bw, 0) };
        let ca = if up { cnt[old + x] as u32 } else { 0 };
        let cl = if lt { cnt[now + x - 1] as u32 } else { 0 };
        let cal = if up && lt { cnt[old + x - 1] as u32 } else { 0 };
        let car = if up && x + 1 < bw { cnt[old + x + 1] as u32 } else { ca };
        let avg = if up && lt { (ca + cl).div_ceil(2) } else { ca + cl };
        let co = if other.is_some() { inner.iter().filter(|&&z| o[z] != 0).count() as u32 } else { 0 };

        // 1. how many of the 7x7 high frequencies are used?
        let nz = if dec { 0 } else { inner.iter().filter(|&&z| b[z] != 0).count() as u32 };
        ctx(&mut h, 0, 1, cc, avg, 0);
        ctx(&mut h, 1, 2, cc, ca, cl);
        ctx(&mut h, 2, 3, cc, bucket(ca), bucket(car));
        ctx(&mut h, 3, 4, cc, co, bucket(avg));
        ctx(&mut h, 4, 5, cc, bucket(cal), bucket(avg) << 4 | bucket(car));
        ctx(&mut h, 5, 6, cc, (ca + cl + cal + car) / 2, 0);
        ctx(&mut h, 6, 7, cc, cl, bucket(co));
        let nz = m.tree(c, &h, 6, 56, nz);
        if nz > 49 {
            return Err(Fail::Corrupt);
        }
        cnt[now + x] = nz as u8;
        let nzb = bucket(nz);

        // 2. those coefficients
        let (mut p1, mut p2, mut togo) = (0, 0, nz);
        for (k, &z) in (0u32..).zip(&inner) {
            if togo == 0 {
                break;
            }
            let z = z & 63;
            let (a, l, al, ot) = (mag(above[z]), mag(left[z]), mag(corner[z]), mag(o[z]));
            // already coded neighbours inside this block (the first row and column come later)
            let (in_row, in_col) = (z & 7 > 1, z > 15);
            let bl = if in_row { b[z - 1] } else { 0 };
            let bu = if in_col { b[z - 8] } else { 0 };
            let bd = if in_row && in_col { b[z - 9] } else { 0 };
            let (near, inside) = ((a * 13 + l * 13 + al * 6 + 8) / 16, mag(bl) + mag(bu));
            let left_b = if togo > 12 { 12 + togo / 8 } else { togo };
            let pos = cc << 6 | k;
            ctx(&mut h, 0, pos, 10, left_b, bucket(near));
            ctx(&mut h, 1, pos, 11, a.min(15), l.min(15));
            ctx(&mut h, 2, pos, 12, left_b, bucket(p1) << 4 | bucket(p2));
            ctx(&mut h, 3, pos, 13, bucket(inside), bucket(near));
            ctx(&mut h, 4, pos, 14, bucket(ot), bucket(near) << 4 | left_b.min(7));
            ctx(&mut h, 5, cc, 15, togo << 6 | (49 - k), bucket(near + p1));
            ctx(&mut h, 6, pos, 16, nzb, bucket(inside + p1 + p2));
            let signs = sgn(above[z]) * 3 + sgn(left[z]);
            let last = [0, sgn(o[z]), sgn(corner[z]), sgn(bl) * 3 + sgn(bu), sgn(bd), k % 7, k % 7];
            for i in 0..JN {
                ctx(&mut hs, i, if i < 6 { pos } else { cc }, 20 + i as u32, signs, last[i]);
            }
            let v = m.value(c, &h, &hs, 0, b[z] as i32);
            if dec {
                b[z] = v as i16;
            }
            togo -= (v != 0) as u32;
            p2 = p1;
            p1 = mag(v);
        }

        // 3. first row and first column, predicted from the neighbour they touch
        for dir in 0..2u32 {
            // dir 0: row 0, touches the block above
            let (step, cross) = if dir != 0 { (8, 1) } else { (1, 8) };
            let (near_b, far_b, have) = if dir != 0 { (left, above, lt) } else { (above, left, up) };
            let count = |b: &Block| (1..8).filter(|k| b[k * step] != 0).count() as u32;
            let n = if dec { 0 } else { count(b) };
            let (nn, nm, no) = (count(near_b), count(far_b), count(o));
            let base = cc << 1 | dir;
            ctx(&mut h, 0, base, 30, nn, nm);
            ctx(&mut h, 1, base, 31, nn, nzb);
            ctx(&mut h, 2, base, 32, nm, nzb);
            ctx(&mut h, 3, base, 33, no, nn);
            ctx(&mut h, 4, base, 34, nn + nm, nzb);
            ctx(&mut h, 5, base, 35, nzb, avg);
            ctx(&mut h, 6, base, 36, nzb, 0);
            let mut togo = m.tree(c, &h, 3, 57 + dir as usize, n);
            for k in 1..8u32 {
                if togo == 0 {
                    break;
                }
                let z = k as usize * step;
                let pr = if have { div_round(edge_predict(b, near_b, &q, z, cross) as i64, q[z]) } else { 0 };
                let (pb, sp, pos) = (bucket(mag(pr)), sgn(pr), base << 3 | k);
                let near = (mag(above[z]) + mag(left[z])).div_ceil(2);
                let prev = if k > 1 { mag(b[z - step]) } else { 0 };
                ctx(&mut h, 0, pos, 40, togo, pb);
                ctx(&mut h, 1, pos, 41, bucket(near), pb);
                ctx(&mut h, 2, pos, 42, togo, bucket(near) << 4 | bucket(prev));
                ctx(&mut h, 3, pos, 43, pb, bucket(mag(o[z])));
                ctx(&mut h, 4, pos, 44, mag(pr).min(40), (togo > 3) as u32);
                ctx(&mut h, 5, pos, 45, nzb, bucket(near) << 4 | bucket(prev));
                ctx(&mut h, 6, base, 46, (togo == 8 - k) as u32, pb << 4 | bucket(prev));
                for i in 0..JN {
                    let last = match i {
                        0 | 1 => pb,
                        2 | 3 => sgn(near_b[z]) << 4 | pb,
                        4 | 5 => sgn(o[z]) << 4 | (pb > 3) as u32,
                        _ => 0,
                    };
                    ctx(&mut hs, i, if i & 1 != 0 { pos } else { base }, 50 + i as u32, sp, last);
                }
                let v = m.value(c, &h, &hs, 1 + dir as usize, b[z] as i32);
                if dec {
                    b[z] = v as i16;
                }
                togo -= (v != 0) as u32;
            }
        }

        // 4. DC: average brightness, from both edges
        let pa = if up { edge_predict(b, above, &q, 0, 8) } else { 0 };
        let pl = if lt { edge_predict(b, left, &q, 0, 1) } else { 0 };
        let sum = pa as i64 + pl as i64;
        // the limits keep the difference below 65536
        let pred = div_round(if up && lt { sum / 2 } else { sum }, q[0]).clamp(-32768, 32767);
        let gap = if up && lt { bucket(mag(div_round(pa as i64 - pl as i64, q[0]))) } else { 15 };
        let ra = if up { res[old + x] as u32 } else { 15 };
        let rl = if lt { res[now + x - 1] as u32 } else { 15 };
        ctx(&mut h, 0, cc, 60, gap, 0);
        ctx(&mut h, 1, cc, 61, ra, rl);
        ctx(&mut h, 2, cc, 62, gap, nzb);
        ctx(&mut h, 3, cc, 63, gap, ra + rl);
        ctx(&mut h, 4, cc, 64, nzb, ra + rl);
        ctx(&mut h, 5, cc, 65, bucket(mag(b[1]) + mag(b[8])), gap);
        ctx(&mut h, 6, cc, 66, 0, 0);
        let da = if up { pa.wrapping_sub(pred.wrapping_mul(q[0] as i32)) } else { 0 };
        for i in 0..JN {
            let mid = match i {
                0..3 => gap,
                3 | 4 => sgn(da),
                _ => 0,
            };
            ctx(&mut hs, i, cc, 70 + i as u32, mid, if i & 1 != 0 { nzb } else { 0 });
        }
        let d = m.value(c, &h, &hs, 3, b[0] as i32 - pred);
        if dec {
            b[0] = i16::try_from(pred + d).map_err(|_| Fail::Corrupt)?;
        }
        res[now + x] = bucket(mag(d)) as u8;
    }
    c.check()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn huffman_codes() {
        let mut h = Huff::EMPTY;
        h.bits[2] = 3;
        h.val[..3].copy_from_slice(&[7, 8, 9]);
        assert!(h.build());
        let mut buf = [0; 1];
        let mut out = Out::new(&mut buf);
        let mut w = BitWriter { out: &mut out, acc: 0, cnt: 0 };
        for s in [9, 7, 8] {
            w.symbol(&h, s).unwrap();
        }
        assert!(w.symbol(&h, 1).is_err());
        w.align(1);
        let mut r = BitReader { b: out.data(), pos: 0, acc: 0, cnt: 0, bad: 0, pad: None };
        assert_eq!([r.symbol(&h), r.symbol(&h), r.symbol(&h)], [9, 7, 8]);
        assert!(r.align() && r.pad == Some(1) && r.pos == out.len());
        h.val[1] = 7;
        assert!(!h.build());
    }

    #[test]
    fn values() {
        let vals = [0, 1, -1, 2, -3, 100, -1000, 32767, -32768, 65535, -65535, 5];
        let (mut m, mut c) = (Model::new(), Rc::encoder());
        let (h, hs) = ([3; JN], [9; JN]);
        for v in vals {
            assert_eq!(m.value(&mut c, &h, &hs, 0, v), v);
        }
        let out = c.finish();
        let (mut m, mut c) = (Model::new(), Rc::decoder(&out));
        for v in vals {
            assert_eq!(m.value(&mut c, &h, &hs, 0, 0), v);
        }
    }

    #[test]
    fn foreign_data() {
        let mut used = 0;
        assert!(matches!(jpeg_parse(b"\xff\xd8\xff", &mut used), Ok(None)) && used == 0);
        assert!(matches!(jpeg_parse(b"\xff\xd8\xff\xd9\0\0\0\0", &mut used), Ok(None)) && used == 2);
        assert!(Jpeg::from_header(b"\xff\xd8\xff\xd9", 100, 1, 1 << 30).is_err());
    }
}
