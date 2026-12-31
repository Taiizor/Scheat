//! Sampled signals: audio, sensor data, medical images, photographs.
//! Predict the next sample with RLS, then code the error adaptively.
//!
//! Parameter of `SEG_MONO` / `SEG_STEREO` segments:
//! * bits 0-12: image width in samples (mono only; 0: not an image)
//! * bit 13: big-endian samples
//! * bit 14: 24-bit samples instead of 16
//! * bits 15-17: offset of the first complete sample (frame) in the segment
//!
//! `SEG_PIX8`: see [`crate::rls::pix_par`].

use crate::common::*;
use crate::rls::*;

pub(crate) const SIG_WMAX: usize = 4096;
pub(crate) const SIG_BE: u32 = 1 << 13;
pub(crate) const SIG_24: u32 = 1 << 14;
pub(crate) const fn sig_phase(p: u32) -> u32 {
    p << 15
}

const NCTX: usize = 104;
const NLEN: usize = 28;
/// Past samples used for one channel.
const MONO_N: usize = 20;
/// Two channels: from the same channel ...
const OWN_N: usize = 20;
/// ... and from the other one.
const OTHER_N: usize = 12;
/// Images: pixels to the left,
const IMG_LEFT: usize = 8;
/// +-3 around the pixel above,
const IMG_UP: i64 = 3;
/// +-2 around the pixel two rows above.
const IMG_UP2: i64 = 2;

/// One independent model per kind of signal.
struct Channel {
    r: [Rls; 4],
    past: [[f64; RLS_MAX]; 2],
    /// Mean |error|, 8 fraction bits.
    avg: [i32; 4],
    err: Box<[u16; PIX_ERR]>,
    len: Box<[[Prob; NLEN]; NCTX]>,
    man: Box<[[[Prob; 8]; NLEN]; NCTX]>,
    low: Box<[[Prob; NLEN]; NLEN]>,
}

pub(crate) struct Sig {
    lim: usize,
    k: [Option<Box<Channel>>; SEG_KINDS],
}

/// Is `par` valid for segments of this kind?
pub(crate) fn sig_par_ok(kind: u8, par: u32) -> bool {
    if kind == SEG_PIX8 {
        return (1..=3).contains(&(par >> 14)) && par & 16383 >= 32;
    }
    let (w, ph) = ((par & 8191) as usize, par >> 15);
    if par >> 18 != 0 || ph >= frame_bytes(kind, par) {
        return false;
    }
    w == 0 || (kind == SEG_MONO && (32..=SIG_WMAX).contains(&w) && par & SIG_24 == 0)
}
/// Size of one sample of every channel.
pub(crate) fn frame_bytes(kind: u8, par: u32) -> u32 {
    (if par & SIG_24 != 0 { 3 } else { 2 }) * (if kind == SEG_STEREO { 2 } else { 1 })
}

/// Context from the expected size of the error: four steps per octave.
#[inline(always)]
fn size_ctx(avg: i32) -> usize {
    let v = avg as u32 + 64;
    let n = ilog2(v);
    ((n - 6) * 4 + (v >> (n - 2) & 3)) as usize
}
#[inline(always)]
fn zigzag(e: i32) -> u32 {
    if e >= 0 { e as u32 * 2 } else { e.unsigned_abs() * 2 - 1 }
}
#[inline(always)]
fn unzigzag(z: u32) -> i32 {
    if z & 1 != 0 { -(z.div_ceil(2) as i32) } else { (z / 2) as i32 }
}

impl Channel {
    fn new() -> Box<Channel> {
        let mut r = [Rls::EMPTY; 4];
        for r in &mut r {
            r.init(MONO_N);
        }
        Box::new(Channel {
            r,
            past: [[0.0; RLS_MAX]; 2],
            avg: [16 << 8; 4],
            err: boxed(0),
            len: boxed([Prob::INIT; NLEN]),
            man: boxed([[Prob::INIT; 8]; NLEN]),
            low: boxed([Prob::INIT; NLEN]),
        })
    }

    #[inline]
    fn code_residual(&mut self, c: &mut Rc, ctx: usize, v: u32) -> u32 {
        let u = v.wrapping_add(1);
        let want = ilog2(u) as usize;
        let (len, man) = (&mut self.len[ctx], &mut self.man[ctx]);
        let mut n = 0;
        while n < NLEN - 1 && c.prob(&mut len[n], want > n) {
            n += 1;
        }
        let (man, low) = (&mut man[n], &mut self.low[n]);
        let mut r = 1u32;
        let mut node = 1;
        for i in (0..n).rev() {
            let b = u >> i & 1 != 0;
            let b = if node < 8 {
                let b = c.prob(&mut man[node], b);
                node = node * 2 + b as usize;
                b
            } else {
                c.prob(&mut low[i], b)
            };
            r = r * 2 + b as u32;
        }
        r - 1
    }

    #[inline]
    fn track(&mut self, ch: usize, t: usize, e: i32) {
        let m = e.abs();
        self.err[t & (PIX_ERR - 1)] = m.min(65535) as u16;
        self.avg[ch] += ((m.min(4_194_303) << 8) - self.avg[ch] + 8) >> 4;
    }

    #[allow(clippy::too_many_arguments)]
    fn pix_code(&mut self, c: &mut Rc, s: &mut [u8], a: usize, end: usize, row: usize, bpp: usize, lim: usize) -> Res<()> {
        let mut off = [0; 24];
        let n = pix_offsets(&mut off, row, bpp);
        for a in a..end {
            let ch = a % bpp;
            let pd = pix_predict(&mut self.r[ch], s, a, lim, &off[..n]);
            let pred = (pd + 0.5) as i32;
            let mut x = if c.decoding() { 0 } else { s[a] as i32 };
            let mut ea = self.avg[ch];
            if a >= lim + row + bpp {
                ea = (ea + pix_energy(&self.err, a, row, bpp) * 32) / 2;
            }
            let z = self.code_residual(c, size_ctx(ea), zigzag(x - pred));
            if c.decoding() {
                x = (pred + unzigzag(z)) & 255;
                s[a] = x as u8;
                c.check()?;
            }
            self.track(ch, a, x - pred);
            self.r[ch].update(x as f64 - pd);
        }
        Ok(())
    }
}

#[inline(always)]
fn get_sample(s: &[u8], a: usize, par: u32) -> i32 {
    if par & SIG_24 != 0 {
        let p = &s[a..a + 3];
        let v = if par & SIG_BE != 0 { (p[0] as u32) << 16 | (p[1] as u32) << 8 | p[2] as u32 } else { (p[2] as u32) << 16 | (p[1] as u32) << 8 | p[0] as u32 };
        return (v ^ 0x80_0000) as i32 - 0x80_0000;
    }
    let v = if par & SIG_BE != 0 { be16(s, a) } else { le16(s, a) };
    v as u16 as i16 as i32
}
fn put_sample(s: &mut [u8], a: usize, par: u32, x: i32) {
    let n = if par & SIG_24 != 0 { 3 } else { 2 };
    for i in 0..n {
        s[a + if par & SIG_BE != 0 { n - 1 - i } else { i }] = (x as u32 >> (8 * i)) as u8;
    }
}
fn raw_bytes(c: &mut Rc, s: &mut [u8]) {
    for x in s {
        let v = c.bits(8, *x as u32);
        if c.decoding() {
            *x = v as u8;
        }
    }
}

impl Sig {
    pub(crate) fn new() -> Sig {
        Sig { lim: 0, k: [const { None }; SEG_KINDS] }
    }

    /// Codes `s[a..end]`. `s` must hold everything since the last call with `cont` =
    /// false. `cont`: this range directly follows the previous one, with the same
    /// parameters. `s` only changes when decoding.
    #[allow(clippy::too_many_arguments)]
    pub(crate) fn code(&mut self, c: &mut Rc, s: &mut [u8], a: usize, end: usize, kind: u8, par: u32, cont: bool) -> Res<()> {
        let k = self.k[kind as usize].get_or_insert_with(Channel::new);
        if !cont {
            self.lim = a;
        }
        let lim = self.lim; // earlier bytes belong to something else
        if kind == SEG_PIX8 {
            return k.pix_code(c, s, a, end, (par & 16383) as usize, PIX_BPP[(par >> 14 & 3) as usize], lim);
        }

        let w: usize = if par & SIG_24 != 0 { 3 } else { 2 };
        let stereo = kind == SEG_STEREO;
        let frame = if stereo { 2 * w } else { w };
        let row = (par & 8191) as usize * w;
        let top = if par & SIG_24 != 0 { 8388607.0 } else { 32767.0 };
        let n = if stereo {
            OWN_N + OTHER_N
        } else if row != 0 {
            IMG_LEFT + 2 * IMG_UP as usize + 1 + 2 * IMG_UP2 as usize + 1
        } else {
            MONO_N
        };
        // a segment may start in the middle of a sample
        let first = (a + (par >> 15) as usize).min(end);
        let last = first + (end - first) / frame * frame;
        raw_bytes(c, &mut s[a..first]);
        for r in &mut k.r[..if stereo { 2 } else { 1 }] {
            if r.n != n {
                r.init(n);
            }
        }
        let mut ch = 0;
        // t: sample number, only used relative to itself
        for (t, a) in (first / w..).zip((first..last).step_by(w)) {
            let mut ea = k.avg[ch];
            let h = &mut k.r[ch].h;
            if stereo {
                h[..OWN_N].copy_from_slice(&k.past[ch][..OWN_N]);
                h[OWN_N..OWN_N + OTHER_N].copy_from_slice(&k.past[1 - ch][..OTHER_N]);
            } else if row != 0 {
                h[..IMG_LEFT].copy_from_slice(&k.past[0][..IMG_LEFT]);
                let def = k.past[0][0];
                let mut at = IMG_LEFT;
                for (up, reach) in [(row, IMG_UP), (2 * row, IMG_UP2)] {
                    for d in (-reach..=reach).rev() {
                        let back = (up as i64 - d * w as i64) as usize; // d samples to the right, one or two rows up
                        h[at] = if a >= lim + back { get_sample(s, a - back, par) as f64 } else { def };
                        at += 1;
                    }
                }
                if a >= lim + row + w {
                    let e = |t: usize| k.err[t & (PIX_ERR - 1)] as i32;
                    let up = t.wrapping_sub(row / w);
                    ea = (ea + (e(up) * 2 + e(up.wrapping_sub(1)) + e(up.wrapping_add(1))) * 64) / 2;
                }
            } else {
                h[..MONO_N].copy_from_slice(&k.past[0][..MONO_N]);
            }
            let pd = k.r[ch].predict();
            let pd = if pd > -top - 1.0 { pd.min(top) } else { -top - 1.0 }; // also if it is not a number
            let pred = (pd + 8388608.5) as i32 - 8388608;
            let mut x = if c.decoding() { 0 } else { get_sample(s, a, par) };
            let z = k.code_residual(c, size_ctx(ea), zigzag(x - pred));
            if c.decoding() {
                put_sample(s, a, par, pred + unzigzag(z));
                x = get_sample(s, a, par);
                c.check()?;
            }
            k.track(ch, t, x - pred);
            k.r[ch].update(x as f64 - pd);
            k.past[ch].copy_within(..RLS_MAX - 1, 1);
            k.past[ch][0] = x as f64;
            if stereo {
                ch ^= 1;
            }
        }
        raw_bytes(c, &mut s[last..end]);
        c.check()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn roundtrip(s: &[u8], kind: u8, par: u32) {
        assert!(sig_par_ok(kind, par));
        let mut c = Rc::encoder();
        let mut t = s.to_vec();
        Sig::new().code(&mut c, &mut t, 0, s.len(), kind, par, false).unwrap();
        assert_eq!(t, s);
        let out = c.finish();
        t.fill(0);
        Sig::new().code(&mut Rc::decoder(&out), &mut t, 0, s.len(), kind, par, false).unwrap();
        assert!(t == s, "kind {kind} par {par:x}");
        let cut = Sig::new().code(&mut Rc::decoder(&out[..out.len() / 2]), &mut t, 0, s.len(), kind, par, false);
        assert_eq!(cut, Err(Fail::Corrupt));
    }

    #[test]
    fn signals() {
        let s: Vec<u8> = (0..20011u32).map(|i| ((i / 7) ^ (i * i >> 11)) as u8).collect();
        for par in [0, sig_phase(1), SIG_BE, SIG_24, SIG_24 | SIG_BE | sig_phase(2), 100] {
            roundtrip(&s, SEG_MONO, par);
            if par != 100 {
                roundtrip(&s, SEG_STEREO, par);
            }
        }
        for class in 1..=3 {
            roundtrip(&s, SEG_PIX8, pix_par(132, class));
        }
    }

    #[test]
    fn zigzag_inverts() {
        for e in [0, 1, -1, 5, -5, 65535, -65535, 16777215, -16777215] {
            assert_eq!(unzigzag(zigzag(e)), e);
        }
    }
}
