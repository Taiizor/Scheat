/* Burrows-Wheeler transform: suffix sorting by induction (Nong, Zhang, Chan), a model for the
 * result, and the way back, from eight places at once. Copyright (c) 2026 Taiizor. MIT License. */
#include "bwt.h"

/* ---------- suffix array ---------- */
/* The text of the first level are bytes, later numbers: the names of substrings */
typedef struct { const u8 *s; const i32 *v; const u8 *small; i32 *sa, *end; i32 n, names; } Sorter;
#define AT(i) (bytes ? x->s[i] : x->v[i])            /* `bytes` is known at compile time */
#define AHEAD 24                                        /* entries, to load from memory in time */
#define STARTS(i) ((i) > 0 && x->small[i] && !x->small[(i) - 1])   /* a smaller suffix after a larger one */

ALWAYS_INLINE void buckets(const Sorter *x, int ends, const int bytes) { /* where the suffixes with a certain first character end or begin */
    memset(x->end, 0, sizeof(i32) * (size_t)x->names);
    for (i32 i = 0; i < x->n; i++) x->end[AT(i)]++;
    for (i32 i = 0, sum = 0; i < x->names; i++) { const i32 k = x->end[i]; sum += k; x->end[i] = ends ? sum : sum - k; }
}
/* Sorts all suffixes, given the order of those that start a run of smaller ones. The suffix before another one is
 * larger than that if its first character is, or if both are equal and the other one is larger than its own next. */
ALWAYS_INLINE void induce(const Sorter *x, const int bytes) {
    i32 *const sa = x->sa, *const to = x->end;
    const i32 n = x->n;
#define LOOK_AHEAD(i) do { const i32 k = sa[i] > 0 ? sa[i] - 1 : 0; PREFETCH(bytes ? (const void *)(x->s + k) : (const void *)(x->v + k)); } while (0)
    buckets(x, 0, bytes);
    sa[to[AT(n - 1)]++] = n - 1;                        /* before all others: nothing follows */
    for (i32 i = 0; i < n; i++) {
        if (i + AHEAD < n) LOOK_AHEAD(i + AHEAD);
        const i32 j = sa[i] - 1;
        if (j >= 0 && AT(j) >= AT(j + 1)) sa[to[AT(j)]++] = j;
    }
    buckets(x, 1, bytes);
    for (i32 i = n; i-- > 0;) {
        if (i >= AHEAD) LOOK_AHEAD(i - AHEAD);
        const i32 j = sa[i] - 1;
        if (j >= 0 && (AT(j) < AT(j + 1) || (AT(j) == AT(j + 1) && i >= to[AT(j)]))) sa[--to[AT(j)]] = j;
    }
#undef LOOK_AHEAD
}
ALWAYS_INLINE int same_part(const Sorter *x, i32 a, i32 b, const int bytes) { /* from one start to the next */
    for (i32 d = 0;; d++) {
        if (a + d >= x->n || b + d >= x->n || AT(a + d) != AT(b + d) || x->small[a + d] != x->small[b + d]) return 0;
        if (d && (STARTS(a + d) || STARTS(b + d))) return STARTS(a + d) && STARTS(b + d);
    }
}
static void sort_names(Env *e, const i32 *v, i32 *sa, i32 n, i32 names);
ALWAYS_INLINE void sort_suffixes(Env *e, const u8 *s, const i32 *v, i32 *sa, i32 n, i32 names, const int bytes) {
    if (n == 1) { sa[0] = 0; return; }
    u8 *small = sch_alloc_raw(e, (size_t)n);            /* is the suffix smaller than the next one? */
    Sorter sorter = { s, v, small, sa, sch_alloc_raw(e, sizeof(i32) * (size_t)names), n, names }, *x = &sorter;
    small[n - 1] = 0;
    for (i32 i = n - 1; i-- > 0;) small[i] = AT(i) < AT(i + 1) || (AT(i) == AT(i + 1) && small[i + 1]);
    /* 1. sort the parts between two starts */
    buckets(x, 1, bytes);
    for (i32 i = 0; i < n; i++) sa[i] = -1;
    for (i32 i = 1; i < n; i++) if (STARTS(i)) sa[--x->end[AT(i)]] = i;
    induce(x, bytes);
    /* 2. number them; equal parts get the same number */
    i32 m = 0, count = 0;
    for (i32 i = 0; i < n; i++) {
        if (STARTS(sa[i])) sa[m++] = sa[i];
    }
    for (i32 i = m; i < n; i++) sa[i] = -1;
    for (i32 i = 0; i < m; i++) {
        if (!i || !same_part(x, sa[i - 1], sa[i], bytes)) count++;
        sa[m + sa[i] / 2] = count - 1;                  /* two starts are never next to each other */
    }
    i32 *const part = sa + n - m;
    for (i32 i = n, k = n; i-- > m;) if (sa[i] >= 0) sa[--k] = sa[i];
    /* 3. the order of the starts, and with it that of everything */
    if (count < m) sort_names(e, part, sa, m, count);
    else for (i32 i = 0; i < m; i++) sa[part[i]] = i;
    for (i32 i = 1, k = 0; i < n; i++) if (STARTS(i)) part[k++] = i;
    for (i32 i = 0; i < m; i++) sa[i] = part[sa[i]];
    for (i32 i = m; i < n; i++) sa[i] = -1;
    buckets(x, 1, bytes);
    for (i32 i = m; i-- > 0;) { const i32 j = sa[i]; sa[i] = -1; sa[--x->end[AT(j)]] = j; }
    induce(x, bytes);
    sch_free(e, x->end);
    sch_free(e, small);
}
static void sort_names(Env *e, const i32 *v, i32 *sa, i32 n, i32 names) { sort_suffixes(e, NULL, v, sa, n, names, 0); }

/* ---------- the model for the transformed text ---------- */
/* Most bytes repeat the last one. After three in a row, one decision says whether that goes on; otherwise,
 * the bits of the byte are predicted by what came recently (order 0, learning fast), and by what follows the
 * last byte and the last different one. A table corrects the result. */
#define RUN 3
typedef struct {
    u16 recent[256], after[256][256], fix[4][2][256][17];       /* fix: by run length, and whether the last byte is still possible */
    u16 run, run_by_length[32], run_by_byte[10][256];
} Model;
#define LEARN(p, rate) (p) = (u16)((p) + (((-bit & 65535) - (int)(p)) >> (rate)))
static Model *model_new(Env *e) {
    Model *m = sch_alloc_raw(e, sizeof *m);
    for (int i = 0; i < 256; i++) m->recent[i] = 32768;
    for (int i = 0; i < 256; i++) for (int k = 0; k < 256; k++) m->after[i][k] = 32768;
    for (int r = 0; r < 4; r++) for (int h = 0; h < 2; h++) for (int i = 0; i < 256; i++) for (int k = 0; k < 17; k++) m->fix[r][h][i][k] = (u16)(k < 16 ? k << 12 : 65535);
    m->run = 50000;
    for (int i = 0; i < 32; i++) m->run_by_length[i] = 50000;
    for (int i = 0; i < 10; i++) for (int k = 0; k < 256; k++) m->run_by_byte[i][k] = 50000;
    return m;
}
static u32 within(u32 p) { return p < 16 ? 16 : p > 65519 ? 65519 : p; }
ALWAYS_INLINE void code_bytes(Model *m, Rc *c, u8 *s, size_t n, const int mode) {
    u32 last = 0, other = 0, run = 0;                   /* the last byte, the one before the run, its length */
    for (size_t i = 0; i < n; i++) {
        const u32 v = mode == RC_DEC ? 0 : s[i];
        if (run >= RUN) {
            const u32 k = run < 16 ? run : run < 32 ? 16 + (run - 16) / 4 : run < 255 ? 20 + run / 32 : 28;
            u16 *const a = &m->run_by_length[k], *const b = &m->run_by_byte[run < 8 ? run : run < 32 ? 8 : 9][last];
            const int bit = rc_bit_m(c, within((5u * *a + 6u * *b + 5u * m->run) >> 4), v == last, mode);
            LEARN(*a, 7);
            LEARN(*b, 5);
            LEARN(m->run, 4);
            if (bit) { if (mode == RC_DEC) s[i] = (u8)last; run++; continue; }
        }
        u16 *const p1 = m->after[last];
        const u16 *const p2 = m->after[other];
        u16 (*const fix)[256][17] = m->fix[run < RUN ? run : RUN];
        const u32 expect = last | 256;
        u32 r = 1, possible = 1;
        for (int b = 7; b >= 0; b--) {
            const u32 p = (7u * m->recent[r] + 7u * p1[r] + 2u * p2[r]) >> 4;
            u16 *const f = &fix[possible][r][p >> 12];
            const int q = f[0] + (((f[1] - f[0]) * (int)(p & 4095)) >> 12);
            const u32 guess = within((3u * (u32)q + p) >> 2);
            const int bit = mode == RC_DEC ? rc_bit_even(c, guess, 0) : rc_bit_m(c, guess, (int)(v >> b & 1), mode);
            LEARN(m->recent[r], 2);
            LEARN(p1[r], 4);
            LEARN(f[0], 6);
            LEARN(f[1], 6);
            r = r * 2 + (u32)bit;
            possible = r == expect >> b;
        }
        r &= 255;
        if (mode == RC_DEC) s[i] = (u8)r;
        if (r == last) run++;
        else { other = last; last = r; run = 0; }
    }
}

void bwt_code(Env *e, Rc *c, u8 *t, size_t n) {
    Model *m = model_new(e);
    if (c->mode == RC_DEC) code_bytes(m, c, t, n, RC_DEC);
    else if (c->mode == RC_ENC) code_bytes(m, c, t, n, RC_ENC);
    else code_bytes(m, c, t, n, RC_DRY);
    sch_free(e, m);
}

/* ---------- blocks ---------- */
/* Rows of the sorted matrix: 0 is the empty suffix. The last column has no byte in the row of the whole text,
 * so the result leaves that row out. row[k] is the one of the suffix at k * part_size(n). */
#define STEP 4096u                                      /* divides a segment and a part */
static size_t part_size(size_t n) { return n / (BWT_ROWS * STEP) * STEP; }
u64 bwt_memory(u64 n) { return 4 * n + 130 * (u64)SEG; }   /* the rows, or a section and its model */

void bwt_sort(Env *e, const u8 *s, size_t n, u8 *t, u32 row[BWT_ROWS]) {
    i32 *sa = sch_alloc_raw(e, n * sizeof(i32));
    sort_suffixes(e, s, NULL, sa, (i32)n, 256, 1);
    const size_t part = part_size(n);
    *t++ = s[n - 1];
    for (size_t i = 0; i < n; i++) {
        const size_t at = (size_t)sa[i];
        if (at) *t++ = s[at - 1];
        if (!(at & (STEP - 1)))
            for (size_t k = 0; k < BWT_ROWS; k++) if (at == k * part) row[k] = (u32)i + 1;
    }
    sch_free(e, sa);
}

typedef struct { u8 *t; const u32 *seg, *next, *row; const u32 *first; const u8 *hint; size_t n; int shift, tasks; } Restore;
static void restore_parts(void *ctx, int task) { /* each thread does some of the parts, all of them at once */
    const Restore *r = ctx;
    const size_t part = part_size(r->n), count = (size_t)(BWT_ROWS / r->tasks), k0 = (size_t)task * count;
    u32 at[BWT_ROWS];
    u8 *to[BWT_ROWS];
    for (size_t k = 0; k < count; k++) at[k] = r->row[k0 + k];
#define PLACE(p) (r->t + (size_t)r->seg[(p) / SEG] * SEG + (p) % SEG)
#define ONE(k, i) do { \
        const u32 a = at[k]; \
        u32 b = r->hint[a >> r->shift]; \
        while (a >= r->first[b + 1]) b++; \
        to[k][i] = (u8)b; \
        at[k] = r->next[a]; \
    } while (0)
    for (size_t i = 0; i < part; i += STEP) {
        for (size_t k = 0; k < count; k++) to[k] = PLACE((k0 + k) * part + i);
        for (size_t j = 0; j < STEP; j++) for (size_t k = 0; k < count; k++) ONE(k, j);
    }
    if (task + 1 < r->tasks) return;
    for (size_t i = BWT_ROWS * part; i < r->n; i++) { to[count - 1] = PLACE(i); ONE(count - 1, 0); } /* the rest follows the last part */
#undef ONE
#undef PLACE
}
void bwt_restore(Env *e, int threads, u8 *t, const u32 *seg, size_t n, const u32 row[BWT_ROWS]) {
    for (int k = 0; k < BWT_ROWS; k++) if (row[k] < 1 || row[k] > n) CORRUPT(e);
    u32 first[257] = { 0 }, to[256];                    /* the rows that begin with a byte */
    const size_t cnt = (n + SEG - 1) / SEG;
#define LENGTH(i) min_sz(SEG, n - (i) * SEG)
    for (size_t i = 0; i < cnt; i++) { const u8 *q = t + (size_t)seg[i] * SEG; for (size_t k = 0; k < LENGTH(i); k++) first[q[k] + 1]++; }
    first[0] = 1;
    for (int b = 0; b < 256; b++) { to[b] = first[b]; first[b + 1] += first[b]; }
    /* next: the row of the suffix without its first byte. All entries stay within 0..n, whatever the data */
    u32 *next = sch_alloc_raw(e, (n + 1) * sizeof(u32)), r = 0;
    next[0] = 0;
    for (size_t i = 0; i < cnt; i++) {
        const u8 *q = t + (size_t)seg[i] * SEG;
        for (size_t k = 0; k < LENGTH(i); k++, r++) { r += r == row[0]; next[to[q[k]]++] = r; }
    }
#undef LENGTH
    int shift = 0;
    while (n >> shift > 65535) shift++;
    u8 *hint = sch_alloc_raw(e, (n >> shift) + 1);      /* the byte that the first of some rows begins with */
    for (size_t i = 0, b = 0; i <= n >> shift; i++) { while (i << shift >= first[b + 1]) b++; hint[i] = (u8)b; }
    Restore job = { t, seg, next, row, first, hint, n, shift, threads >= 8 ? 8 : threads >= 4 ? 4 : threads >= 2 ? 2 : 1 };
    sch_parallel(job.tasks, job.tasks, restore_parts, &job);
    sch_free(e, hint);
    sch_free(e, next);
}
