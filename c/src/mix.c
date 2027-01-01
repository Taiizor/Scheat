/* Context mixing: many small models predict each bit, a gated linear network
 * weighs them, an arithmetic coder turns the result into output.
 * Follows the ideas of Matt Mahoney's PAQ family.
 * Copyright (c) 2026 Taiizor. MIT License. */
#include "code.h"
#include "mix.h"
#include "rls.h"

#define MIX_CTX 14
#define MIX_IN 32
#define MATCH_MIN 6
#define APM_BINS 25

typedef struct { u16 p; u8 hist, n; } Slot;             /* P(1), last 7 bits, count */
typedef struct { u16 chk, pad; Slot s[15]; } Bucket;    /* binary tree of 4 bits, 64 bytes */

struct Mix {
    /* mixer weights (16 fraction bits), selected by different aspects of the context */
    i32 w_c0[4][256][MIX_IN], w_c1[2048][MIX_IN], w_col[2048][MIX_IN], w_pix[2048][MIX_IN];
    i32 w_state[4][256][MIX_IN], w_final[4][1024][4];
    i32 apm1[65536][APM_BINS], apm2[65536][APM_BINS];   /* 22-bit probabilities */
    Slot order0[256];
    Rls ir[4];
    u16 ierr[PIX_ERR];
    u16 ind[4][MIX_CTX + 1][256][4], mm_p[64];
    Bucket *tab[MIX_CTX];
    u32 *mm;
    size_t tab_size, mm_size;
    size_t line, line2, mptr;
    u32 tab_mask, word, prev, prev2, seen;
    int mm_shift, mlen, full;
};

/* ARM64: the last four instructions, and for every opcode the last two */
typedef struct { u32 w[4], same[256], same2[256]; } Arm;

static u16 rate[256];
static u8 confidence[256], count_class[256];
static u8 x86_one[256], x86_two[256], x86_address[256];

void mix_tables(void) {
    x86_opcodes(x86_one, x86_two);
    address_opcodes(x86_address);
    for (int i = 0; i < 256; i++) {
        u32 r = 655360u / (u32)(10 * i + 16);           /* 65536 / (n + 1.6) */
        rate[i] = (u16)(r < 409 ? 409 : r);
        confidence[i] = (u8)(i > 3 ? 4 : i);
        count_class[i] = i < 8 ? 0 : i < 16 ? 1 : i < 40 ? 2 : 3;
    }
}

static int contexts(int full) { return full == 2 ? 14 : full ? 10 : 6; }
static size_t table_buckets(size_t bytes, int tab_bits) {
    size_t n = 1u << 10;
    while (n < bytes / 2 && n < (size_t)1 << tab_bits) n *= 2;
    return n;
}
static int match_bits(size_t bytes) {
    int b = 12;
    while (b < 22 && (size_t)1 << b < 2 * bytes) b++;
    return b;
}
/* The memory figure is part of the output, so it must not depend on the size of pointers:
 * this is sizeof(Mix) on 64-bit systems. */
#define MIX_SIZE 14445920u
typedef char mix_size_is_enough[sizeof(Mix) <= MIX_SIZE ? 1 : -1];
size_t mix_memory(size_t bytes, int full, int tab_bits) {
    return MIX_SIZE + table_buckets(bytes, tab_bits) * sizeof(Bucket) * (size_t)contexts(full) + ((size_t)4 << match_bits(bytes));
}

static void set_tabs(Mix *m) {
    for (int i = 1; i < contexts(m->full); i++) m->tab[i] = m->tab[0] + (size_t)i * (m->tab_mask + 1u);
}
Mix *mix_new(Env *e, size_t bytes, int full, int tab_bits) {
    Mix *m = sch_alloc(e, sizeof *m);
    size_t n = table_buckets(bytes, tab_bits);
    m->full = full;
    m->tab_mask = (u32)n - 1;
    m->tab_size = n * sizeof(Bucket) * (size_t)contexts(full);
    m->tab[0] = sch_alloc(e, m->tab_size);
    set_tabs(m);
    int mb = match_bits(bytes);
    m->mm_shift = 64 - mb;
    m->mm_size = (size_t)4 << mb;
    m->mm = sch_alloc(e, m->mm_size);
    for (int i = 0; i < 256; i++) { m->order0[i].p = 32768; m->order0[i].hist = 1; }
    for (int h = 0; h < 256; h++) {                     /* start: share of ones in the history */
        int len = 0, ones = 0;
        while (h >> (len + 1)) { ones += h >> len & 1; len++; }
        u16 v = (u16)(65535 * (10 * ones + 4) / (10 * len + 8));
        for (int k = 0; k < 4; k++) for (int i = 0; i <= MIX_CTX; i++) for (int q = 0; q < 4; q++) m->ind[k][i][h][q] = v;
    }
    for (int i = 0; i < 64; i++) m->mm_p[i] = (u16)(65535 - 20000 / (i + 1));
    i32 *w = &m->w_c0[0][0][0];
    size_t sets = offsetof(Mix, w_final) / sizeof(i32) / MIX_IN;
    for (size_t i = 0; i < sets * MIX_IN; i++) w[i] = i % MIX_IN == (size_t)(full == 2 ? 31 : full ? 19 : 15) ? 0 : full == 2 ? 7864 : full ? 9830 : 13107;
    for (int k = 0; k < 4; k++) for (int i = 0; i < 1024; i++) for (int j = 0; j < 3; j++) m->w_final[k][i][j] = full ? 21845 : 32768;
    for (int j = 0; j < APM_BINS; j++) m->apm1[0][j] = squash14((j - 12) * 16384) << 6;
    for (int i = 1; i < 65536; i++) memcpy(m->apm1[i], m->apm1[0], sizeof m->apm1[0]);
    memcpy(m->apm2, m->apm1, sizeof m->apm1);
    return m;
}
Mix *mix_clone(Env *e, const Mix *w) {
    Mix *m = sch_alloc_raw(e, sizeof *m);
    memcpy(m, w, sizeof *m);
    m->tab[0] = sch_alloc_raw(e, m->tab_size);
    memcpy(m->tab[0], w->tab[0], m->tab_size);
    set_tabs(m);
    m->mm = sch_alloc_raw(e, m->mm_size);
    memcpy(m->mm, w->mm, m->mm_size);
    return m;
}
Mix *mix_detach(Env *e, Mix *m) { /* survives the Env; see mix_free_detached() */
    sch_detach(e, m->tab[0]);
    sch_detach(e, m->mm);
    return sch_detach(e, m);
}
void mix_free_detached(Mix *m) {
    sch_free_detached(m->tab[0]);
    sch_free_detached(m->mm);
    sch_free_detached(m);
}
void mix_free(Env *e, Mix *m) {
    sch_free(e, m->tab[0]);
    sch_free(e, m->mm);
    sch_free(e, m);
}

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
    s->p = (u16)(s->p + (((t - s->p) * (i32)rate[s->n]) >> 16));
    s->n = (u8)(s->n + (s->n < 255));
    const u32 h = (u32)s->hist * 2 + (u32)bit;
    s->hist = (u8)(h > 255 ? (h & 127) | 128 : h);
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

#define MIX_FULL 2
#define MIX_NAME mix_max_generic
#define MIX_TARGET
#include "mix_code.inc"
#define MIX_FULL 1
#define MIX_NAME mix_full_generic
#define MIX_TARGET
#include "mix_code.inc"
#define MIX_FULL 0
#define MIX_NAME mix_lite_generic
#define MIX_TARGET
#include "mix_code.inc"

typedef void (*MixFn)(Mix *, Rc *, u8 *, size_t, size_t, u32);
#if (defined(__GNUC__) || defined(__clang__)) && defined(__x86_64__) && !defined(__AVX2__) && !defined(SCHEAT_NO_DISPATCH)
#define MIX_DISPATCH 1
#define MIX_FULL 2
#define MIX_NAME mix_max_avx2
#define MIX_TARGET __attribute__((target("avx2")))
#include "mix_code.inc"
#define MIX_FULL 1
#define MIX_NAME mix_full_avx2
#define MIX_TARGET __attribute__((target("avx2")))
#include "mix_code.inc"
#define MIX_FULL 0
#define MIX_NAME mix_lite_avx2
#define MIX_TARGET __attribute__((target("avx2")))
#include "mix_code.inc"
#endif

void mix_code(Mix *m, Rc *c, u8 *s, size_t a, size_t end, u32 par) {
    static const MixFn generic[3] = { mix_lite_generic, mix_full_generic, mix_max_generic };
#if defined(MIX_DISPATCH)
    static const MixFn avx2[3] = { mix_lite_avx2, mix_full_avx2, mix_max_avx2 };
    if (__builtin_cpu_supports("avx2")) { avx2[m->full](m, c, s, a, end, par); return; }
#endif
    generic[m->full](m, c, s, a, end, par);
}
