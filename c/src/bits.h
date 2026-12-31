/* Bit-level readers and writers for the formats Scheat takes apart.
 * Copyright (c) 2026 Taiizor. MIT License. */
#ifndef SCHEAT_BITS_H
#define SCHEAT_BITS_H
#include "common.h"

/* least significant bit first (deflate, GIF) */
typedef struct { const u8 *b; size_t n, pos; int bad; } BitR;   /* pos: in bits */
static inline u32 br_peek(const BitR *r, int k) {               /* k <= 16 */
    const size_t i = r->pos >> 3;
    u32 v = 0;
    if (LIKELY(i + 4 <= r->n)) v = le32(r->b + i);
    else for (size_t j = 0; i + j < r->n; j++) v |= (u32)r->b[i + j] << (8 * j);
    return v >> (r->pos & 7) & ((1u << k) - 1);
}
static inline u32 br_get(BitR *r, int k) {
    const u32 v = br_peek(r, k);
    r->pos += (size_t)k;
    if (r->pos > r->n * 8) r->bad = 1;
    return v;
}
typedef struct { Buf out; u64 acc; int n; } BitW;               /* n: bits waiting in acc */
static inline void bw_put(BitW *w, u32 v, int k) {              /* k <= 32, v < 2^k */
    w->acc |= (u64)v << w->n;
    w->n += k;
    while (w->n >= 8) { buf_u8(&w->out, (unsigned)(w->acc & 255)); w->acc >>= 8; w->n -= 8; }
}
static inline void bw_align(BitW *w) { if (w->n) bw_put(w, 0, 8 - w->n); }
static inline size_t bw_bits(const BitW *w) { return w->out.n * 8 + (size_t)w->n; }
#endif
