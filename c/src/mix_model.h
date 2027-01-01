/* The state of the context mixing model, and the steps that both versions of the bit loop share (mix.c, mix_avx2.c).
 * Copyright (c) 2026 Taiizor. MIT License. */
#ifndef SCHEAT_MIX_MODEL_H
#define SCHEAT_MIX_MODEL_H
#include "code.h"
#include "mix.h"
#include "rls.h"

/* The same calculation with AVX2, chosen at run time */
#if !defined(SCHEAT_NO_DISPATCH) && (((defined(__GNUC__) || defined(__clang__)) && defined(__x86_64__)) || (defined(_MSC_VER) && defined(_M_X64) && !defined(_M_ARM64EC)))
#define MIX_HAS_AVX2 1
#else
#define MIX_HAS_AVX2 0
#endif

#define MIX_CTX 14
#define MIX_IN 32
#define MATCH_MIN 6
#define APM_BINS 25

typedef struct { u16 p; u8 hist, n; } Slot;             /* P(1), last 7 bits, count */
typedef struct { u16 chk, pad; Slot s[15]; } Bucket;    /* binary tree of 4 bits, 64 bytes */

/* Is the next byte the one after the last match? Answered before the contexts are looked at, and if the answer
 * is almost certain, this one decision replaces the eight for the bits (since version 1.5) */
#define SURE_BITS 16
typedef struct {
    u16 by_length[30][16];                              /* length of the match, the last four guesses */
    u16 by_last[65536], by_four[1 << SURE_BITS], by_word[1 << SURE_BITS];     /* the byte, and what comes before it */
    i32 w[30][4];
} Sure;

struct Mix {
    /* mixer weights (16 fraction bits), selected by different aspects of the context */
    i32 w_c0[4][256][MIX_IN], w_c1[2048][MIX_IN], w_col[2048][MIX_IN], w_pix[2048][MIX_IN];
    i32 w_state[4][256][MIX_IN], w_final[4][1024][4];
    i32 apm1[65536][APM_BINS], apm2[65536][APM_BINS];   /* 22-bit probabilities */
    Bucket *order0;                                     /* behind the tables: the first 4 bits, then 16 for the others */
    Rls ir[4];
    u16 ierr[PIX_ERR];
    u32 ind[4][MIX_CTX + 1][256][4];                    /* stretch(p) << 16 | p */
    u16 mm_p[64];
    Sure sure;
    Bucket *tab[MIX_CTX];
    u32 *mm;
    size_t tab_size, mm_size;
    size_t line, line2, mptr;
    u32 tab_mask, word, prev, prev2, seen;
    int mm_shift, mlen, full, skip;
    u32 mhist;                                          /* the last eight guesses of the match; 0: there is none */
};

/* ARM64: the last four instructions, and for every opcode the last two */
typedef struct { u32 w[4], same[256], same2[256]; } Arm;

extern u16 mix_rate[256];                       /* learning rate of a slot, by count */
extern u8 mix_confidence[256], mix_class[256];  /* how much a slot counts, and its row in the history maps */
extern u8 mix_bits_used[64];                    /* number of significant bits */
extern u8 mix_letters[256];                     /* in words: itself, as a small letter; others: 0 */
extern u8 mix_one[256], mix_two[256], mix_address[256];     /* x86 opcodes */
#if MIX_HAS_AVX2
void mix_lite_avx2(Mix *m, Rc *c, u8 *s, size_t a, size_t end, u32 par);
void mix_full_avx2(Mix *m, Rc *c, u8 *s, size_t a, size_t end, u32 par);
void mix_max_avx2(Mix *m, Rc *c, u8 *s, size_t a, size_t end, u32 par);
#endif

static inline u32 with_stretch(int p) { return (u32)stretch16((u32)p) << 16 | (u32)p; }
static inline void map_update(u32 *q, i32 y, int n) { const i32 p = (i32)(*q & 0xffff); *q = with_stretch(p + (((y - p) >> 7) & -(n != 0))); }
#define PREFETCH_BUCKET(m, i, h, mask) do { \
        const Bucket *pb = &(m)->tab[i][(h) * 0x9E3779B1u >> 7 & (mask) & ~1u]; \
        PREFETCH(pb); \
        PREFETCH(pb + 1); \
    } while (0)
static inline Bucket *find_bucket(Bucket *t, u32 mask, u32 h) {
    const u32 x = h * 0x9E3779B1u >> 7 & mask;
    const u16 chk = (u16)(h * 0x85EBCA6Bu >> 16 | 1);
    Bucket *a = &t[x], *b = &t[x ^ 1];
    if (a->chk == chk) return a;
    if (b->chk == chk) return b;
    if (a->chk && (!b->chk || b->s[0].n < a->s[0].n)) a = b;    /* evict the less used one */
    a->chk = chk;
    for (int k = 0; k < 15; k++) { a->s[k].p = 32768; a->s[k].hist = 1; a->s[k].n = 0; }
    return a;
}
static inline void slot_update(Slot *s, int bit) {
    const i32 t = -bit & 65535;
    s->p = (u16)(s->p + (((t - s->p) * (i32)mix_rate[s->n]) >> 16));
    s->n = (u8)(s->n + (s->n < 255));
    const u32 h = (u32)s->hist * 2 + (u32)bit;
    s->hist = (u8)(h > 255 ? (h & 127) | 128 : h);
}
#define SURE 65000              /* of 65536: from here on, the one decision is taken */
#define SURE_GATE 52000         /* and below this, not even considered */
#define SURE_W (1 << 17)
typedef struct { int p, n; i32 *w, x[4]; u16 *q[4]; } Guess;
static inline void sure_guess(Sure *m, Guess *g, int len, u32 hist, u32 c4, u32 word, u32 ch) {
    const int k = len < 16 ? len : len < 32 ? 16 + (len - 16) / 4 : len < 256 ? 20 + len / 32 : len < 1024 ? 28 : 29;
    g->q[0] = &m->by_length[k][hist & 15];
    g->p = *g->q[0];
    g->n = 1;
    if (g->p < SURE_GATE) { g->p = 1; return; }
    g->w = m->w[k];
    g->q[1] = &m->by_last[(c4 & 255) << 8 | ch];
    g->q[2] = &m->by_four[(c4 * 0x9E3779B1u ^ (ch + 256) * 0x2F0B4C47u) >> (32 - SURE_BITS)];
    g->q[3] = &m->by_word[((word + (c4 & 255)) * 0x85EBCA6Bu ^ (ch + 256) * 0x2F0B4C47u) >> (32 - SURE_BITS)];
    i32 d = 0;
    for (int i = 0; i < 4; i++) { g->x[i] = stretch16(*g->q[i]); d += g->x[i] * g->w[i]; }
    const int p = squash14(d >> 10);
    g->p = p < 1 ? 1 : p > 65520 ? 65520 : p;
    g->n = 4;
}
static inline void sure_learn(Guess *g, int yes) {
    const i32 y = -yes & 65535;
    if (g->n > 1) {
        const i32 e = (y - g->p) * 12 >> 10;
        for (int i = 0; i < 4; i++) {
            const i32 v = g->w[i] + ((g->x[i] * e + 8192) >> 14);
            g->w[i] = v > SURE_W ? SURE_W : v < -SURE_W ? -SURE_W : v;
            *g->q[i] = (u16)(*g->q[i] + ((y - *g->q[i]) >> (i ? 5 : 6)));
        }
    } else *g->q[0] = (u16)(*g->q[0] + ((y - *g->q[0]) >> 6));
}
static inline i32 dot(const i32 *w, const i32 *x, int n) {
    i32 s = 0;
    for (int i = 0; i < n; i++) s += w[i] * x[i] >> 10;
    return s;
}
#define W_MAX (1 << 19)         /* 8.0; keeps w * x inside 32 bits */
static inline void train(i32 *w, const i32 *x, i32 e, int n) {
    for (int i = 0; i < n; i++) {
        i32 v = w[i] + ((x[i] * e + 8192) >> 14);
        v = v > W_MAX ? W_MAX : v;
        w[i] = v < -W_MAX ? -W_MAX : v;
    }
}
static inline i32 clamp_w2(i64 v) { return v > (1 << 18) ? 1 << 18 : v < -(1 << 18) ? -(1 << 18) : (i32)v; }
/* adaptive probability map: "when the network says st, what really happens?" */
static inline int apm_get(i32 *t, i32 st, i32 **slot) {
    const int x = st + 12 * 16384, j = x >> 14, f = (x & 16383) >> 7;
    *slot = &t[j + (f >= 64)];
    return (t[j] * (128 - f) + t[j + 1] * f) >> 13;
}
static inline int logistic_arg(i32 d, i32 slope) {
    const i64 v = (i64)d * slope >> 8;
    return v > SQ_MAX ? SQ_MAX : v < -SQ_MAX ? -SQ_MAX : (int)v;
}
/* If prediction errors followed a logistic distribution around pd: probability
 * that the next bit is 1, given that the value lies in [v, v + 2 * half) */
static inline u32 logistic_bit(int v, int half, i32 pd32, i32 slope) {
#define EDGE(x) squash14(logistic_arg((x) * 32 - 16 - pd32, slope))
    const int a = v ? EDGE(v) : 0, m = EDGE(v + half), z = v + 2 * half > 255 ? 65536 : EDGE(v + 2 * half);
#undef EDGE
    const u32 p = (u32)((i64)((z - m) * 2 + 1) * 65535 / ((z - a) * 2 + 3));
    return p > 65535 ? 65535 : p;
}
#endif
