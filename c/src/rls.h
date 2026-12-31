/* Recursive least squares: a linear predictor that keeps re-fitting itself.
 * This is the only floating point code in Scheat. Only + - * / and
 * comparisons on binary64 are used, in a fixed order, so that every
 * conforming platform computes bit-identical predictions.
 * Copyright (c) 2026 Taiizor. MIT License. */
#ifndef SCHEAT_RLS_H
#define SCHEAT_RLS_H
#include "common.h"

#define RLS_MAX 32
#define RLS_LAMBDA 0.998
#define RLS_INV_LAMBDA 1.002004008016032    /* the double nearest to 1 / 0.998 */

typedef struct { int n; double w[RLS_MAX], h[RLS_MAX], p[RLS_MAX][RLS_MAX]; } Rls;

static inline void rls_init(Rls *r, int n) {
    r->n = n;
    for (int i = 0; i < RLS_MAX; i++) {
        r->w[i] = 0;
        for (int j = 0; j < RLS_MAX; j++) r->p[i][j] = i == j ? 1 : 0;
    }
    r->w[0] = 1;
}
static inline double rls_predict(const Rls *r) {
    double s = 0;
    for (int i = 0; i < r->n; i++) s += r->w[i] * r->h[i];
    return s;
}
static inline void rls_update(Rls *r, double err) {
    double g[RLS_MAX], d = RLS_LAMBDA, tr = 0;
    const int n = r->n;
    for (int i = 0; i < n; i++) g[i] = 0;
    for (int j = 0; j < n; j++) {
        const double hj = r->h[j], *pj = r->p[j];
        for (int i = 0; i < n; i++) g[i] += pj[i] * hj;
    }
    for (int i = 0; i < n; i++) d += r->h[i] * g[i];
    for (int i = 0; i < n; i++) r->w[i] += g[i] * err / d;
    for (int i = 0; i < n; i++) {
        const double k = g[i] / d;
        double *pi = r->p[i];
        for (int j = 0; j < n; j++) pi[j] = (pi[j] - k * g[j]) * RLS_INV_LAMBDA;
    }
    for (int i = 0; i < n; i++) {               /* keep the matrix exactly symmetric */
        for (int j = 0; j < i; j++) r->p[j][i] = r->p[i][j];
        tr += r->p[i][i];
    }
    /* start over if it degenerates; the decoder does so at the same moment */
    if (!(tr > 0 && tr < 1e9) || !(r->w[0] > -1e6 && r->w[0] < 1e6)) rls_init(r, n);
}

/* ---------- 8-bit pixels: rows of `row` bytes, `bpp` bytes per pixel ---------- */
#define PIX_ERR 32768u          /* ring of recent prediction errors; longer than any row */
static inline int pix_offsets(size_t *off, size_t row, size_t bpp) {
    int n = 0;
    const size_t same[10] = { bpp, 2 * bpp, row, row + bpp, row - bpp, 2 * row, row - 2 * bpp, 2 * row - bpp, 3 * bpp, row + 2 * bpp };
    for (int i = 0; i < (bpp == 1 ? 10 : 8); i++) off[n++] = same[i];
    for (size_t k = 1; k < bpp; k++) { off[n++] = k; off[n++] = row + k; off[n++] = bpp + k; }
    return n;
}
static inline double pix_predict(Rls *r, const u8 *s, size_t pos, size_t lim, const size_t *off, int n) {
    if (r->n != n + 1) rls_init(r, n + 1);
    const double def = pos > lim ? s[pos - 1] : 128;
    for (int i = 0; i < n; i++) r->h[i] = (pos >= lim + off[i] ? (double)s[pos - off[i]] : def) - 128;
    r->h[n] = 16;
    double pd = rls_predict(r) + 128;
    return !(pd > 0) ? 0 : pd > 255 ? 255 : pd;
}
/* 8 x the mean prediction error around pos */
static inline int pix_energy(const u16 *er, size_t pos, size_t row, size_t bpp) {
#define ER(o) er[(pos - (o)) & (PIX_ERR - 1)]
    return ER(row) * 2 + ER(row + bpp) + ER(row - bpp) + ER(bpp) * 3 + ER(1);
#undef ER
}
static const u8 PIX_BPP[4] = { 0, 1, 3, 4 };    /* top two bits of a pixel parameter */
#define PIX_PAR(row, cls) ((u32)(cls) << 14 | (u32)(row))
#define PIX_ROW_MAX 16383u
#endif
