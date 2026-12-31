//! Recursive least squares: a linear predictor that keeps re-fitting itself.
//!
//! This is the only floating point code besides the numeric tables. Only `+ - * /`
//! and comparisons on binary64 are used, in a fixed order, so that every
//! conforming platform computes bit-identical predictions. Never reorder the
//! operations and never use `mul_add` here.

pub(crate) const RLS_MAX: usize = 32;
const LAMBDA: f64 = 0.998;
/// The double nearest to 1 / 0.998.
const INV_LAMBDA: f64 = 1.002004008016032;

#[derive(Clone)]
pub(crate) struct Rls {
    pub(crate) n: usize,
    w: [f64; RLS_MAX],
    pub(crate) h: [f64; RLS_MAX],
    p: [[f64; RLS_MAX]; RLS_MAX],
}

impl Rls {
    /// `n` is 0 until the first use.
    pub(crate) const EMPTY: Rls = Rls { n: 0, w: [0.0; RLS_MAX], h: [0.0; RLS_MAX], p: [[0.0; RLS_MAX]; RLS_MAX] };

    pub(crate) fn init(&mut self, n: usize) {
        self.n = n;
        self.w = [0.0; RLS_MAX];
        self.w[0] = 1.0;
        self.p = [[0.0; RLS_MAX]; RLS_MAX];
        for i in 0..RLS_MAX {
            self.p[i][i] = 1.0;
        }
    }

    #[inline]
    pub(crate) fn predict(&self) -> f64 {
        let n = self.n.min(RLS_MAX);
        let mut s = 0.0;
        for (w, h) in self.w[..n].iter().zip(&self.h[..n]) {
            s += w * h;
        }
        s
    }

    #[inline]
    pub(crate) fn update(&mut self, err: f64) {
        let n = self.n.min(RLS_MAX);
        let h = &self.h[..n];
        let mut g = [0.0; RLS_MAX];
        let g = &mut g[..n];
        for (hj, pj) in h.iter().zip(&self.p) {
            for (g, p) in g.iter_mut().zip(&pj[..n]) {
                *g += p * hj;
            }
        }
        let mut d = LAMBDA;
        for (h, g) in h.iter().zip(&*g) {
            d += h * g;
        }
        for (w, g) in self.w[..n].iter_mut().zip(&*g) {
            *w += g * err / d;
        }
        // only the lower half is computed; the copy keeps the matrix exactly symmetric
        let mut tr = 0.0;
        for i in 0..n {
            let (upper, rest) = self.p.split_at_mut(i);
            let row = &mut rest[0][..=i];
            let k = g[i] / d;
            for (p, gj) in row.iter_mut().zip(&*g) {
                *p = (*p - k * gj) * INV_LAMBDA;
            }
            for (up, p) in upper.iter_mut().zip(&*row) {
                up[i] = *p;
            }
            tr += row[i];
        }
        // start over if it degenerates; the decoder does so at the same moment
        if !(tr > 0.0 && tr < 1e9 && self.w[0] > -1e6 && self.w[0] < 1e6) {
            self.init(n);
        }
    }
}

// ---------- 8-bit pixels: rows of `row` bytes, `bpp` bytes per pixel ----------

/// Ring of recent prediction errors; longer than any row.
pub(crate) const PIX_ERR: usize = 32768;
pub(crate) const PIX_ROW_MAX: usize = 16383;
/// Bytes per pixel, by the top two bits of a pixel parameter.
pub(crate) const PIX_BPP: [usize; 4] = [0, 1, 3, 4];

pub(crate) fn pix_par(row: usize, class: u32) -> u32 {
    class << 14 | row as u32
}

/// Distances of the neighbours used for the prediction. Returns their number.
pub(crate) fn pix_offsets(off: &mut [usize; 24], row: usize, bpp: usize) -> usize {
    let same = [bpp, 2 * bpp, row, row + bpp, row - bpp, 2 * row, row - 2 * bpp, 2 * row - bpp, 3 * bpp, row + 2 * bpp];
    let mut n = if bpp == 1 { 10 } else { 8 };
    off[..n].copy_from_slice(&same[..n]);
    for k in 1..bpp {
        off[n] = k;
        off[n + 1] = row + k;
        off[n + 2] = bpp + k;
        n += 3;
    }
    n
}

#[inline]
pub(crate) fn pix_predict(r: &mut Rls, s: &[u8], pos: usize, lim: usize, off: &[usize]) -> f64 {
    let n = off.len();
    if r.n != n + 1 {
        r.init(n + 1);
    }
    let def = if pos > lim { s[pos - 1] as f64 } else { 128.0 };
    for (h, &o) in r.h.iter_mut().zip(off) {
        *h = (if pos >= lim + o { s[pos - o] as f64 } else { def }) - 128.0;
    }
    r.h[n] = 16.0;
    let pd = r.predict() + 128.0;
    // not a number counts as 0, unlike with clamp()
    if pd > 0.0 { if pd > 255.0 { 255.0 } else { pd } } else { 0.0 }
}

/// 8 x the mean prediction error around `pos`.
#[inline(always)]
pub(crate) fn pix_energy(er: &[u16; PIX_ERR], pos: usize, row: usize, bpp: usize) -> i32 {
    let e = |o: usize| er[pos.wrapping_sub(o) & (PIX_ERR - 1)] as i32;
    e(row) * 2 + e(row + bpp) + e(row - bpp) + e(bpp) * 3 + e(1)
}
