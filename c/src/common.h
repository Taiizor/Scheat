/* Scheat - internal definitions shared by every module.
 * Copyright (c) 2026 Taiizor. MIT License. */
#ifndef SCHEAT_COMMON_H
#define SCHEAT_COMMON_H

#include <setjmp.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "scheat.h"

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int16_t i16;
typedef int32_t i32;
typedef int64_t i64;

/* The signal predictor (rls.h) is the only floating point code. It needs plain
 * IEEE-754 binary64 arithmetic: no excess precision, no contraction, no fast-math. */
#include <float.h>
#if defined(__FAST_MATH__)
#error "Scheat must not be compiled with -ffast-math: archives would not be portable"
#endif
#if defined(FLT_EVAL_METHOD) && FLT_EVAL_METHOD != 0 && FLT_EVAL_METHOD != 1
#error "Scheat needs FLT_EVAL_METHOD 0 or 1 (on 32-bit x86 use -msse2 -mfpmath=sse)"
#endif

#if defined(_MSC_VER) && !defined(__clang__)
#pragma fp_contract(off)                        /* GCC and Clang: -ffp-contract=off, see CMakeLists.txt */
#endif
#if defined(__GNUC__) || defined(__clang__)
#define PREFETCH(p) __builtin_prefetch(p)
#define ALWAYS_INLINE static inline __attribute__((always_inline))
#define NORETURN __attribute__((noreturn))
#define LIKELY(x) __builtin_expect(!!(x), 1)
#define UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#define PREFETCH(p) ((void)(p))
#define ALWAYS_INLINE static inline
#define NORETURN _Noreturn
#define LIKELY(x) (x)
#define UNLIKELY(x) (x)
#endif

/* ---------- error handling ----------
 * Every job (one thread of work) owns an Env. fail() unwinds to the job's
 * setjmp point; everything allocated through the Env is then released. */
typedef struct MemNode { struct MemNode *next, *prev; size_t size; } MemNode;
typedef struct Env {
    jmp_buf jb;
    int err;
    MemNode mem;           /* list head */
    struct Env *child;     /* see sch_env_child() */
} Env;

NORETURN void sch_fail(Env *e, int err);
void sch_env_init(Env *e);
void sch_env_free(Env *e);                       /* release everything still owned */
/* A nested Env for something that may fail without failing the job. It has its
 * own setjmp point and is released with the parent at the latest. */
Env *sch_env_child(Env *e);
void sch_env_child_free(Env *e);
void *sch_alloc(Env *e, size_t n);               /* zeroed, 64-byte aligned */
void *sch_alloc_raw(Env *e, size_t n);           /* not zeroed */
void *sch_grow(Env *e, void *p, size_t n);       /* realloc; keeps contents */
void sch_free(Env *e, void *p);
void *sch_detach(Env *e, void *p);               /* keep p beyond the Env's life */
void sch_adopt(Env *e, void *p);                 /* take ownership of a detached block */
void sch_free_detached(void *p);
void *sch_resize_detached(void *p, size_t used, size_t n);

#define CORRUPT(e) sch_fail((e), SCHEAT_ERROR_CORRUPT)

/* growable byte buffer */
typedef struct { u8 *b; size_t n, cap, max; Env *e; } Buf;  /* max: more than that is an error; 0: no limit */
void buf_need(Buf *b, size_t extra);
void buf_spread(Buf *b, size_t from, size_t piece, size_t before, size_t after); /* gaps around every piece of b[from..] */
static inline void buf_u8(Buf *b, unsigned v) { if (b->n == b->cap) buf_need(b, 1); b->b[b->n++] = (u8)v; }
void buf_put(Buf *b, const void *p, size_t n);
void buf_varint(Buf *b, u64 v);
void buf_le32(Buf *b, u32 v);
void buf_le64(Buf *b, u64 v);

/* bounded reader */
typedef struct { const u8 *b; size_t n, pos; Env *e; } Rd;
unsigned rd_u8(Rd *r);
u64 rd_varint(Rd *r);
u32 rd_le32(Rd *r);
u64 rd_le64(Rd *r);
const u8 *rd_bytes(Rd *r, size_t n);

static inline u32 le32(const u8 *b) { return b[0] | (u32)b[1] << 8 | (u32)b[2] << 16 | (u32)b[3] << 24; }
static inline u32 be32(const u8 *b) { return (u32)b[0] << 24 | (u32)b[1] << 16 | (u32)b[2] << 8 | b[3]; }
static inline u32 le16(const u8 *b) { return b[0] | (u32)b[1] << 8; }
static inline u32 be16(const u8 *b) { return (u32)b[0] << 8 | b[1]; }
static inline void wr_be32(u8 *b, u32 v) { b[0] = (u8)(v >> 24); b[1] = (u8)(v >> 16); b[2] = (u8)(v >> 8); b[3] = (u8)v; }
static inline size_t min_sz(size_t a, size_t b) { return a < b ? a : b; }
static inline int ilog2_u32(u32 v) { int n = 0; while (v >>= 1) n++; return n; } /* v >= 1 */

/* the up to eight bytes before pos, most recent in the low byte */
static inline u64 last8(const u8 *s, size_t pos) {
    u64 v = 0;
    for (size_t k = 1; k <= 8 && k <= pos; k++) v |= (u64)s[pos - k] << (8 * (k - 1));
    return v;
}

u32 sch_crc32(const u8 *b, size_t n);
u32 sch_adler32(const u8 *b, size_t n);
u64 sch_xxh64(const u8 *b, size_t n, u64 seed);

/* ---------- threads ---------- */
int sch_cpu_count(void);
void sch_once(void (*fn)(void));                  /* fn runs exactly once per process */
/* Runs fn(ctx, i) for i in [0, count) on up to `threads` threads. */
size_t sch_add(size_t *shared, size_t v);       /* thread-safe *shared += v; returns the sum */
void sch_parallel(int threads, int count, void (*fn)(void *ctx, int i), void *ctx);

/* ---------- numeric tables (tables.c) ----------
 * Probabilities are 16 bit, P(bit = 1). The logistic domain ("stretch") is
 * ln(p / (1 - p)): 8 fraction bits for model inputs, 14 for mixer output. */
extern i16 sch_stretch[4098];
extern u16 sch_squash[3076];
extern u32 sch_cost[4096];        /* -log2(p) in 1/65536 bit */
void sch_tables_init(void);
static inline int stretch16(u32 p16) { return sch_stretch[p16 >> 4]; }
#define SQ_MAX (12 * 16384 - 1)
static inline int squash14(int x) { /* x: 14 fraction bits; result 0..65535 */
    if (x > SQ_MAX) x = SQ_MAX;
    if (x < -SQ_MAX) x = -SQ_MAX;
    x += 12 * 16384;
    int i = x >> 7, f = x & 127;
    return (sch_squash[i] * (128 - f) + sch_squash[i + 1] * f) >> 7;
}

/* ---------- binary arithmetic coder ---------- */
enum { RC_ENC, RC_DEC, RC_DRY };
typedef struct {
    u64 low, range, code;
    u64 cost;             /* RC_DRY: accumulated cost in 1/65536 bit */
    Buf out;              /* RC_ENC */
    const u8 *in;         /* RC_DEC */
    size_t ipos, in_n;
    Env *e;
    int mode;
} Rc;

void rc_start_enc(Rc *c, Env *e);
void rc_start_dec(Rc *c, Env *e, const u8 *in, size_t n);
void rc_start_dry(Rc *c);
void rc_finish(Rc *c);
void rc_carry(Rc *c);
u32 rc_next32(Rc *c);
void rc_flush32(Rc *c);

static inline u32 rc_cost(u32 p1, int bit) { /* cost of coding `bit`, 1/65536 bit */
    const u32 no = (u32)bit - 1, q = ((p1 ^ no) - no + (no & 65536)) >> 4;     /* (bit ? p1 : 65536 - p1) >> 4 */
    return sch_cost[q > 4095 ? 4095 : q];
}
/* `mode` is a parameter so that hot loops can fix it at compile time */
ALWAYS_INLINE int rc_bit_m(Rc *c, u32 p1, int bit, const int mode) { /* p1 = P(bit = 1), 1..65535 */
    if (mode == RC_DRY) { c->cost += rc_cost(p1, bit); return bit; }
    const u64 bound = (c->range >> 16) * p1;
    if (mode == RC_DEC) {
        bit = c->code < bound;
        if (bit) c->range = bound;
        else { c->code -= bound; c->range -= bound; }
        if (UNLIKELY(c->range < (1ull << 32))) { c->range <<= 32; c->code = c->code << 32 | rc_next32(c); }
        return bit;
    }
    if (bit) c->range = bound;
    else {
        c->low += bound;
        c->range -= bound;
        if (UNLIKELY(c->low < bound)) rc_carry(c);
    }
    if (UNLIKELY(c->range < (1ull << 32))) rc_flush32(c);
    return bit;
}
/* The same without branches that depend on the bit: for models whose bits are hard to guess */
static inline int rc_bit_even(Rc *c, u32 p1, int bit) {
    if (c->mode == RC_DRY) { c->cost += rc_cost(p1, bit); return bit; }
    const u64 bound = (c->range >> 16) * p1, rest = c->range - bound;
    if (c->mode == RC_DEC) {
        const u64 zero = (u64)(c->code < bound) - 1;        /* all ones if the bit is 0 */
        c->code -= bound & zero;
        c->range = bound ^ ((bound ^ rest) & zero);
        if (UNLIKELY(c->range < (1ull << 32))) { c->range <<= 32; c->code = c->code << 32 | rc_next32(c); }
        return (int)(zero + 1);
    }
    const u64 zero = (u64)bit - 1, more = bound & zero;
    c->low += more;
    c->range = bound ^ ((bound ^ rest) & zero);
    if (UNLIKELY(c->low < more)) rc_carry(c);
    if (UNLIKELY(c->range < (1ull << 32))) rc_flush32(c);
    return bit;
}
static inline int rc_bit(Rc *c, u32 p1, int bit) { return rc_bit_m(c, p1, bit, c->mode); }
u32 rc_bits(Rc *c, int n, u32 v);            /* n <= 32 raw bits, high first */

/* Adaptive bit: average of a fast and a slow estimate */
typedef struct { u16 fast, slow; } Prob;
#define PROB_INIT { 32768, 32768 }
void prob_init(Prob *p, size_t n);
ALWAYS_INLINE int rc_prob_m(Rc *c, Prob *p, int bit, const int mode) {
    u32 p1 = ((u32)p->fast + p->slow) >> 1;
    if (p1 < 32) p1 = 32;
    if (p1 > 65535 - 32) p1 = 65535 - 32;
    bit = rc_bit_m(c, p1, bit, mode);
    if (bit) {
        p->fast = (u16)(p->fast + ((65535 - p->fast) >> 5));
        p->slow = (u16)(p->slow + ((65535 - p->slow) >> 8));
    } else {
        p->fast = (u16)(p->fast - (p->fast >> 5));
        p->slow = (u16)(p->slow - (p->slow >> 8));
    }
    return bit;
}
static inline int rc_prob(Rc *c, Prob *p, int bit) { return rc_prob_m(c, p, bit, c->mode); }
int rc_tree(Rc *c, Prob *p, int nbits, int v);    /* p has 1 << nbits entries */
typedef struct { Prob len[40], top[40]; } NumModel;
void num_init(NumModel *m);
u32 rc_num(Rc *c, NumModel *m, u32 v);            /* Elias-gamma style, adaptive */

/* ---------- segments ---------- */
#define SEG 32768u
enum { SEG_GEN, SEG_MONO, SEG_STEREO, SEG_PIX8, SEG_RAW, SEG_TEXT, SEG_KINDS };     /* the last two have no parameter */

/* A region known to be uncompressed pixels or audio (found by the parsers) */
/* Parameters of machine code among the general segments; only in hints and for context mixing */
#define PAR_CODE 65536u                 /* and above */
#define PAR_X86 (PAR_CODE | 0u)         /* + 1: 64-bit */
#define PAR_ARM64 (PAR_CODE | 4u)       /* + position of the first instruction modulo 4 */
#define PAR_CODE_OK(par) ((par) >> 3 == PAR_CODE >> 3 && (par) != PAR_X86 + 2 && (par) != PAR_X86 + 3)
typedef struct { size_t a, end; u32 par; u8 kind; } Hint;
typedef struct { Hint *h; size_t n, cap; } Hints;

#endif
