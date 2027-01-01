/* Context mixing: many small models predict each bit, a gated linear network
 * weighs them, an arithmetic coder turns the result into output.
 * Follows the ideas of Matt Mahoney's PAQ family.
 * Copyright (c) 2026 Taiizor. MIT License. */
#include "mix_model.h"
#if MIX_HAS_AVX2 && defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif

u16 mix_rate[256];
u8 mix_confidence[256], mix_class[256], mix_bits_used[64], mix_letters[256], mix_one[256], mix_two[256], mix_address[256];

void mix_tables(void) {
    x86_opcodes(mix_one, mix_two);
    address_opcodes(mix_address);
    for (int i = 0; i < 256; i++) {
        u32 r = 655360u / (u32)(10 * i + 16);           /* 65536 / (n + 1.6) */
        mix_rate[i] = (u16)(r < 409 ? 409 : r);
        mix_confidence[i] = (u8)(i > 3 ? 4 : i);
        mix_class[i] = i < 8 ? 0 : i < 16 ? 1 : i < 40 ? 2 : 3;
        mix_letters[i] = (u8)(i >= 'A' && i <= 'Z' ? i + 32 : (i >= 'a' && i <= 'z') || (i >= '0' && i <= '9') || i >= 128 ? i : 0);
        if (i < 64) while (i >> mix_bits_used[i]) mix_bits_used[i]++;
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
/* The memory figure is part of the output, so it must never change: this was sizeof(Mix) on
 * 64-bit systems up to version 1.3; now it is 61 KB more. */
#define MIX_SIZE 14445920u
#define SURE_SIZE 394656u       /* what skipping needs in addition */
size_t mix_memory(size_t bytes, int full, int tab_bits, int skip) {
    return MIX_SIZE + (skip ? SURE_SIZE : 0u) + table_buckets(bytes, tab_bits) * sizeof(Bucket) * (size_t)contexts(full) + ((size_t)4 << match_bits(bytes));
}

#define ORDER0 (22 * sizeof(Bucket))
static void set_tabs(Mix *m) {
    m->order0 = (Bucket *)(void *)((u8 *)m->tab[0] + m->tab_size);
    for (int i = 1; i < contexts(m->full); i++) m->tab[i] = m->tab[0] + (size_t)i * (m->tab_mask + 1u);
}
Mix *mix_new(Env *e, size_t bytes, int full, int tab_bits, int skip) {
    Mix *m = sch_alloc(e, sizeof *m);
    size_t n = table_buckets(bytes, tab_bits);
    m->full = full;
    m->skip = skip;
    m->tab_mask = (u32)n - 1;
    m->tab_size = n * sizeof(Bucket) * (size_t)contexts(full);
    m->tab[0] = sch_alloc(e, m->tab_size + ORDER0);
    set_tabs(m);
    int mb = match_bits(bytes);
    m->mm_shift = 64 - mb;
    m->mm_size = (size_t)4 << mb;
    m->mm = sch_alloc(e, m->mm_size);
    for (int i = 0; i < 17; i++) for (int k = 0; k < 15; k++) { m->order0[i].s[k].p = 32768; m->order0[i].s[k].hist = 1; }
    for (int h = 0; h < 256; h++) {                     /* start: share of ones in the history */
        int len = 0, ones = 0;
        while (h >> (len + 1)) { ones += h >> len & 1; len++; }
        u16 v = (u16)(65535 * (10 * ones + 4) / (10 * len + 8));
        for (int k = 0; k < 4; k++) for (int i = 0; i <= MIX_CTX; i++) for (int q = 0; q < 4; q++) m->ind[k][i][h][q] = with_stretch(v);
    }
    for (int i = 0; i < 64; i++) m->mm_p[i] = (u16)(skip && i > 40 ? 50000 : 65535 - 20000 / (i + 1));
    Sure *z = &m->sure;
    for (int i = 0; i < 30; i++) {
        for (int k = 0; k < 16; k++) z->by_length[i][k] = i < 8 ? 50000 : 62000;
        for (int k = 0; k < 4; k++) z->w[i][k] = 20000;
    }
    for (int i = 0; i < 65536; i++) z->by_last[i] = 57000;
    for (int i = 0; i < 1 << SURE_BITS; i++) z->by_four[i] = z->by_word[i] = 57000;
    i32 *w = &m->w_c0[0][0][0];
    size_t sets = offsetof(Mix, w_final) / sizeof(i32) / MIX_IN;
    for (size_t i = 0; i < sets * MIX_IN; i++) w[i] = i % MIX_IN == (size_t)(full == 2 ? 31 : full ? 23 : 15) ? 0 : full == 2 ? 7864 : full ? 9830 : 13107;
    for (int k = 0; k < 4; k++) for (int i = 0; i < 1024; i++) for (int j = 0; j < 3; j++) m->w_final[k][i][j] = full ? 21845 : 32768;
    for (int j = 0; j < APM_BINS; j++) m->apm1[0][j] = squash14((j - 12) * 16384) << 6;
    for (int i = 1; i < 65536; i++) memcpy(m->apm1[i], m->apm1[0], sizeof m->apm1[0]);
    memcpy(m->apm2, m->apm1, sizeof m->apm1);
    return m;
}
Mix *mix_clone(Env *e, const Mix *w) {
    Mix *m = sch_alloc_raw(e, sizeof *m);
    memcpy(m, w, sizeof *m);
    m->tab[0] = sch_alloc_raw(e, m->tab_size + ORDER0);
    memcpy(m->tab[0], w->tab[0], m->tab_size + ORDER0);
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

#define MIX_FULL 2
#define MIX_NAME mix_max_generic
#define MIX_SCOPE static
#include "mix_code.inc"
#define MIX_FULL 1
#define MIX_NAME mix_full_generic
#define MIX_SCOPE static
#include "mix_code.inc"
#define MIX_FULL 0
#define MIX_NAME mix_lite_generic
#define MIX_SCOPE static
#include "mix_code.inc"

/* may be chosen at run time: does this processor, and the system, support AVX2? */
#if MIX_HAS_AVX2
static int has_avx2(void) {
#if defined(_MSC_VER) && !defined(__clang__)
    int r[4];
    __cpuid(r, 0);
    if (r[0] < 7) return 0;
    __cpuid(r, 1);
    if ((r[2] >> 27 & 3) != 3 || (_xgetbv(0) & 6) != 6) return 0;
    __cpuidex(r, 7, 0);
    return r[1] >> 5 & 1;
#else
    return __builtin_cpu_supports("avx2");
#endif
}
#endif

typedef void (*MixFn)(Mix *, Rc *, u8 *, size_t, size_t, u32);

void mix_code(Mix *m, Rc *c, u8 *s, size_t a, size_t end, u32 par) {
    static const MixFn generic[3] = { mix_lite_generic, mix_full_generic, mix_max_generic };
#if MIX_HAS_AVX2
    static const MixFn avx2[3] = { mix_lite_avx2, mix_full_avx2, mix_max_avx2 };
    if (has_avx2()) { avx2[m->full](m, c, s, a, end, par); return; }
#endif
    generic[m->full](m, c, s, a, end, par);
}
