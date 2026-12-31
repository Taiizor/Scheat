/* Sampled signals: audio, sensor data, medical images, photographs.
 * Predict the next sample with RLS, then code the error adaptively.
 * Copyright (c) 2026 Taiizor. MIT License. */
#include "sampled.h"
#include "rls.h"

#define NCTX 104
#define NLEN 28
#define MONO_N 20      /* past samples used for one channel */
#define OWN_N 20       /* two channels: from the same channel ... */
#define OTHER_N 12     /* ... and from the other one */
#define IMG_LEFT 8     /* images: pixels to the left, */
#define IMG_UP 3       /* +-3 around the pixel above, */
#define IMG_UP2 2      /* +-2 around the pixel two rows above */
#define ERR_RING 16384u

typedef struct {
    Rls r[4];
    double past[2][RLS_MAX];
    i32 avg[4];                         /* mean |error|, 8 fraction bits */
    u16 err[PIX_ERR];
    Prob len[NCTX][NLEN], man[NCTX][NLEN][8], low[NLEN][NLEN];
} Channel;                              /* one independent model per kind of signal */
struct Sig { Env *e; size_t lim; Channel *k[SEG_KINDS]; };

Sig *sig_new(Env *e) {
    Sig *g = sch_alloc(e, sizeof *g);
    g->e = e;
    return g;
}
static Channel *channel(Sig *g, int kind) {
    Channel *k = g->k[kind];
    if (k) return k;
    k = g->k[kind] = sch_alloc(g->e, sizeof *k);
    for (int i = 0; i < 4; i++) { rls_init(&k->r[i], MONO_N); k->avg[i] = 16 << 8; }
    prob_init(&k->len[0][0], NCTX * NLEN);
    prob_init(&k->man[0][0][0], NCTX * NLEN * 8);
    prob_init(&k->low[0][0], NLEN * NLEN);
    return k;
}

int sig_par_ok(int kind, u32 par) {
    if (kind == SEG_PIX8) return par >> 14 >= 1 && par >> 14 <= 3 && (par & 16383) >= 32;
    u32 w = par & 8191, ph = par >> 15;
    if (par >> 18 || ph >= (par & SIG_24 ? 3u : 2u) * (kind == SEG_STEREO ? 2 : 1)) return 0;
    if (w && (kind != SEG_MONO || w < 32 || w > SIG_WMAX || par & SIG_24)) return 0;
    return 1;
}

/* context from the expected size of the error: four steps per octave */
static int size_ctx(i32 avg) {
    u32 v = (u32)avg + 64;
    int n = ilog2_u32(v);
    return (n - 6) * 4 + (int)(v >> (n - 2) & 3);
}
static u32 code_residual(Channel *k, Rc *c, int ctx, u32 v) {
    u32 u = v + 1, r = 1;
    int n = ilog2_u32(u), i = 0, node = 1;
    while (i < NLEN - 1 && rc_prob(c, &k->len[ctx][i], n > i)) i++;
    n = i;
    for (i = n - 1; i >= 0; i--) {
        int b = (int)(u >> i & 1);
        if (node < 8) { b = rc_prob(c, &k->man[ctx][n][node], b); node = node * 2 + b; }
        else b = rc_prob(c, &k->low[n][i], b);
        r = r * 2 + (u32)b;
    }
    return r - 1;
}
static u32 zigzag(i32 e) { return e >= 0 ? (u32)e * 2 : (u32)-(i64)e * 2 - 1; }
static i32 unzigzag(u32 z) { return z & 1 ? -(i32)((z + 1) / 2) : (i32)(z / 2); }
static void track(Channel *k, int ch, size_t t, i32 e) {
    i32 m = e < 0 ? -e : e;
    k->err[t & (PIX_ERR - 1)] = (u16)(m < 65535 ? m : 65535);
    if (m > 4194303) m = 4194303;
    k->avg[ch] += ((m << 8) - k->avg[ch] + 8) >> 4;
}

static void pix_code(Channel *k, Rc *c, u8 *s, size_t a, size_t end, size_t row, size_t bpp, size_t lim) {
    size_t off[24];
    const int n = pix_offsets(off, row, bpp);
    for (; a < end; a++) {
        int ch = (int)(a % bpp);
        double pd = pix_predict(&k->r[ch], s, a, lim, off, n);
        i32 pred = (i32)(pd + 0.5), x = c->mode == RC_DEC ? 0 : s[a], ea = k->avg[ch];
        if (a >= lim + row + bpp) ea = (ea + pix_energy(k->err, a, row, bpp) * 32) / 2;
        u32 z = code_residual(k, c, size_ctx(ea), zigzag(x - pred));
        if (c->mode == RC_DEC) { x = (pred + unzigzag(z)) & 255; s[a] = (u8)x; }
        track(k, ch, a, x - pred);
        rls_update(&k->r[ch], x - pd);
    }
}

static i32 get_sample(const u8 *p, u32 par) {
    if (par & SIG_24) {
        u32 v = par & SIG_BE ? (u32)p[0] << 16 | (u32)p[1] << 8 | p[2] : (u32)p[2] << 16 | (u32)p[1] << 8 | p[0];
        return (i32)(v ^ 0x800000) - 0x800000;
    }
    u32 v = par & SIG_BE ? be16(p) : le16(p);
    return (i32)(v ^ 0x8000) - 0x8000;
}
static void put_sample(u8 *p, u32 par, i32 x) {
    int n = par & SIG_24 ? 3 : 2;
    for (int i = 0; i < n; i++) p[par & SIG_BE ? n - 1 - i : i] = (u8)((u32)x >> (8 * i) & 255);
}
static void raw_bytes(Rc *c, u8 *s, size_t a, size_t end) {
    for (; a < end; a++) {
        u32 v = rc_bits(c, 8, c->mode == RC_DEC ? 0 : s[a]);
        if (c->mode == RC_DEC) s[a] = (u8)v;
    }
}

void sig_code(Sig *g, Rc *c, u8 *s, size_t a, size_t end, int kind, u32 par, int cont) {
    Channel *k = channel(g, kind);
    if (!cont) g->lim = a;
    const size_t lim = g->lim;            /* earlier bytes belong to something else */
    if (kind == SEG_PIX8) { pix_code(k, c, s, a, end, par & 16383, PIX_BPP[par >> 14], lim); return; }

    const size_t w = par & SIG_24 ? 3 : 2, nch = kind == SEG_STEREO ? 2 : 1, frame = w * nch;
    const size_t row = (par & 8191) * w;
    const i32 top = par & SIG_24 ? 8388607 : 32767;
    const int n = nch == 2 ? OWN_N + OTHER_N : row ? IMG_LEFT + 2 * IMG_UP + 1 + 2 * IMG_UP2 + 1 : MONO_N;
    /* a segment may start in the middle of a sample */
    size_t first = min_sz(a + (par >> 15), end), last = first + (end - first) / frame * frame;
    raw_bytes(c, s, a, first);
    for (size_t i = 0; i < nch; i++) if (k->r[i].n != n) rls_init(&k->r[i], n);
    size_t t = first / w;                 /* sample number, only used relative to itself */
    for (a = first; a < last; a += w, t++) {
        const int ch = nch == 2 ? (int)((a - first) / w & 1) : 0;
        Rls *r = &k->r[ch];
        i32 ea = k->avg[ch];
        memcpy(r->h, k->past[ch], (size_t)(nch == 2 ? OWN_N : row ? IMG_LEFT : MONO_N) * sizeof(double));
        if (nch == 2) memcpy(r->h + OWN_N, k->past[1 - ch], OTHER_N * sizeof(double));
        else if (row) {
            double *h = r->h + IMG_LEFT;
            const double def = k->past[0][0];
            for (int d = IMG_UP; d >= -IMG_UP; d--) {      /* a + d samples, one row up */
                size_t back = row - (size_t)((i64)d * (i64)w);
                *h++ = a >= lim + back ? get_sample(s + a - back, par) : def;
            }
            for (int d = IMG_UP2; d >= -IMG_UP2; d--) {
                size_t back = 2 * row - (size_t)((i64)d * (i64)w);
                *h++ = a >= lim + back ? get_sample(s + a - back, par) : def;
            }
            if (a >= lim + row + w) {
                size_t W = row / w;
                ea = (ea + (k->err[(t - W) & (PIX_ERR - 1)] * 2 + k->err[(t - W - 1) & (PIX_ERR - 1)] + k->err[(t - W + 1) & (PIX_ERR - 1)]) * 64) / 2;
            }
        }
        double pd = rls_predict(r);
        if (!(pd > -(double)top - 1)) pd = -(double)top - 1;
        if (pd > top) pd = top;
        const i32 pred = (i32)(pd + 8388608.5) - 8388608;
        i32 x = c->mode == RC_DEC ? 0 : get_sample(s + a, par);
        u32 z = code_residual(k, c, size_ctx(ea), zigzag(x - pred));
        if (c->mode == RC_DEC) {
            put_sample(s + a, par, pred + unzigzag(z));
            x = get_sample(s + a, par);
        }
        track(k, ch, t, x - pred);
        rls_update(r, x - pd);
        memmove(k->past[ch] + 1, k->past[ch], (RLS_MAX - 1) * sizeof(double));
        k->past[ch][0] = x;
    }
    raw_bytes(c, s, last, end);
}
