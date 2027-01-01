/* Per-segment analysis: text, records, pixels, sound or incompressible?
 * Copyright (c) 2026 Taiizor. MIT License. */
#include "analyse.h"
#include "bwt.h"
#include "lz.h"
#include "mix.h"
#include "rls.h"
#include "sampled.h"

#define CHUNK 32u                   /* segments analysed by one job */
#define LT_BITS 18
#define RECORD_MAX 1024u
#define COST_MAX (~0ull >> 8)
typedef struct { u16 t[3][1 << LT_BITS]; i32 w[3]; } Light;
#define LAST_BITS 16
typedef struct { i16 x[4096 + SIG_WMAX]; u32 cnt[RECORD_MAX + 1], each[SEG], last[1 << LAST_BITS]; } Scratch;

/* log2(v) with 16 fraction bits, interpolated linearly */
static u32 lg(u64 v) {
    int n = 0;
    while (v >> (n + 1)) n++;
    return (u32)n * 65536 + (u32)(n > 16 ? v >> (n - 16) : v << (16 - n)) - 65536;
}
/* cost of the segment with a plain order-0 model */
static u64 order0_cost(const u8 *s, size_t n) {
    u32 c[256] = { 0 };
    u64 t = 0;
    for (size_t i = 0; i < n; i++) c[s[i]]++;
    for (int i = 0; i < 256; i++) if (c[i]) t += (u64)c[i] * (lg(n) - lg(c[i]));
    return t;
}
/* a miniature of the mixing model: orders 1-3. each[]: the cost of every byte */
static u64 light_cost(Light *l, const u8 *s, size_t a, size_t end, u32 *each) {
    u64 cost = 0;
    for (size_t pos = a; pos < end; pos++) {
        const u64 before = cost;
        const u32 c = (u32)last8(s, pos);
        const u32 h[3] = { (c & 255) << 8, (c & 0xffff) * 0x9E3779B1u >> (32 - LT_BITS), ((c & 0xffffff) + 1) * 0x85EBCA6Bu >> (32 - LT_BITS) };
        u32 c0 = 1;
        for (int b = 7; b >= 0; b--) {
            const int bit = s[pos] >> b & 1;
            u16 *q[3];
            i32 x[3], d = 0;
            for (int i = 0; i < 3; i++) {
                q[i] = &l->t[i][i ? (h[i] ^ c0 * 0x9E35u) & ((1u << LT_BITS) - 1) : h[i] | c0];
                x[i] = stretch16(*q[i]);
                d += l->w[i] * x[i] >> 10;
            }
            const int p = squash14(d), y = bit ? 65535 : 0;
            cost += rc_cost((u32)(p < 1 ? 1 : p), bit);
            const i32 e = (y - p) * 197 >> 10;
            for (int i = 0; i < 3; i++) {
                l->w[i] += (x[i] * e + 8192) >> 14;
                *q[i] = (u16)(*q[i] + ((y - *q[i]) >> 4));
            }
            c0 = c0 * 2 + (u32)bit;
        }
        each[pos - a] = (u32)(cost - before);
    }
    return cost;
}
/* The part of that cost that a dictionary saves: what repeats something not far back. Tables do that, signals never */
static u64 repeated_cost(Scratch *z, const u8 *s, size_t a, size_t end) {
    enum { WINDOW = 1 << 18, LEN = 16, TOKEN = 24 << 16 };
    const size_t from = a > WINDOW ? a - WINDOW : 0;
    size_t done = a;
    u64 sum = 0;
    memset(z->last, 0, sizeof z->last);
    for (size_t i = from; i + LEN <= end; i++) {
        const u8 *p = s + i;
        const u32 h = le32(p) * 0x9E3779B1u ^ le32(p + 4) * 0x85EBCA6Bu ^ le32(p + 8) * 0xC2B2AE35u ^ le32(p + 12) * 0x27D4EB2Fu;
        u32 *last = &z->last[h >> (32 - LAST_BITS)];
        if (i >= a && *last && !memcmp(s + from + *last - 1, p, LEN)) {
            u64 t = 0;
            for (size_t k = i > done ? i : done; k < i + LEN; k++) t += z->each[k - a];
            if (i > done || done == a) t = t > TOKEN ? t - TOKEN : 0;
            sum += t;
            done = i + LEN;
        }
        *last = (u32)(i - from) + 1;
    }
    return sum;
}
/* 16-bit samples: roughly how many bits do the differences between neighbours need? */
static u64 diff_cost(const u8 *s, size_t a, size_t end, size_t step) {
    u64 sum = 0, n = 0;
    for (size_t p = a + step; p + 1 < end; p += 2, n++) {
        const i32 d = (i32)(i16)le16(s + p) - (i16)le16(s + p - step);
        sum += (u32)(d < 0 ? -d : d);
    }
    return n ? (u64)(lg(sum * 256 / n + 128) - 6 * 65536) * n : COST_MAX;
}
/* 16-bit images: how many samples back does the data resemble itself most? */
static u32 row_width(Scratch *z, const u8 *s, size_t a, size_t end, u32 prev) {
    enum { N = 4096 };
    i16 *x = z->x;
    const size_t t0 = a >= 2 * SIG_WMAX ? a : a + 2 * SIG_WMAX;
    if (t0 + 2 * N > end) return 0;
    for (size_t i = 0; i < N + SIG_WMAX; i++) x[i] = (i16)le16(s + t0 - 2 * SIG_WMAX + 2 * i);
    u64 sum = 0;
    u32 best = ~0u, dp = ~0u, w = 0;
    for (u32 k = 32; k <= SIG_WMAX; k++) {
        const i16 *p = x + SIG_WMAX, *q = p - k;
        u32 d = 0;
        for (int i = 0; i < N; i++) { const i32 v = p[i] - q[i]; d += (u32)(v < 0 ? -v : v); }
        sum += d;
        if (k == prev) dp = d;
        if (d < best) { best = d; w = k; }
    }
    if ((u64)best * 10 > sum / (SIG_WMAX - 31) * 7) return 0;
    return prev && dp <= best + best / 5 ? prev : w;     /* change the width only for a reason */
}
/* Text (0), binary (1), or records: at which distance do bytes repeat most often? */
static u32 layout(Scratch *z, const u8 *s, size_t a, size_t end) {
    const size_t n = end - a;
    size_t txt = 0;
    for (size_t p = a; p < end; p++) txt += (s[p] >= 32 && s[p] < 127) || s[p] == 10 || s[p] == 13 || s[p] == 9 || s[p] >= 0xC2;
    if (txt * 100 >= n * 90) return 0;
    if (n < 4 * RECORD_MAX) return 1;
    u32 best = 0, rb = 0;
    u64 sum = 0;
    for (u32 r = 3; r <= RECORD_MAX; r++) {
        const u8 *p = s + a + RECORD_MAX, *q = p - r;
        const size_t m = n - RECORD_MAX;
        u32 c = 0;
        for (size_t i = 0; i < m; i++) c += p[i] == q[i];
        z->cnt[r] = c;
        sum += c;
        if (c > best) { best = c; rb = r; }
    }
    const u64 avg = sum / (RECORD_MAX - 2);
    if ((u64)best * 2 < avg * 5 || (u64)best * 20 < avg * 20 + n) return 1;
    for (u32 r = 3; r < rb; r++)                         /* the record itself, not a multiple */
        if (rb % r == 0 && (u64)z->cnt[r] * 5 > avg + 4 * (u64)best) return r;
    return rb;
}

static u64 dry_cost(Sig *g, Rc *c, u8 *s, size_t a, size_t end, int kind, u32 par, int cont) {
    rc_start_dry(c);
    sig_code(g, c, s, a, end, kind, par, cont);
    return c->cost;
}

static void analyse_chunk(void *ctx, int j) {
    Analysis *A = ctx;
    Env env, *e = &env;
    sch_env_init(e);
    if (setjmp(e->jb)) { A->err = e->err; sch_env_free(e); return; }
    const size_t i0 = (size_t)j * CHUNK, i1 = min_sz(i0 + CHUNK, A->nseg);
    u8 *s = (u8 *)(uintptr_t)A->s;                       /* only read: the coder runs dry */
    Scratch *z = sch_alloc_raw(e, sizeof *z);
    Rc *c = sch_alloc(e, sizeof *c);
    Light *l = NULL;
    Sig *g[3] = { NULL, NULL, NULL };                    /* mono, stereo, image */
    u32 W = 0;
    for (size_t i = i0; i < i1; i++) {
        const size_t a = i * SEG, end = min_sz(a + SEG, A->n);
        const u64 raw = (u64)(end - a) << 19;
        int kind = SEG_GEN;
        u32 par = 0;
        const Hint *H = hint_at(A->hints, a, end);
        const u64 h0 = order0_cost(s + a, end - a);
        if (H && (H->kind == SEG_GEN || H->kind == SEG_PIX8)) {
            A->kind[i] = (u8)(A->mixing ? SEG_GEN : H->kind);
            A->par[i] = A->mixing || H->kind == SEG_PIX8 ? H->par : 0;
            continue;
        }
        const u64 d0 = diff_cost(s, a, end, 2), d1 = diff_cost(s, a + 1, end, 2), d2 = diff_cost(s, a, end, 4);
        const u64 dm = d0 < d1 ? d0 : d1, dmin = dm < d2 ? dm : d2;
        const int sound = H != NULL || (A->signals && dmin < h0 - h0 / 16);
        const int noise = h0 > raw - raw / 64;
        if (sound || noise) {
            if (!l) {
                l = sch_alloc_raw(e, sizeof *l);
                for (int k = 0; k < 3; k++) { l->w[k] = 26214; for (u32 q = 0; q < 1u << LT_BITS; q++) l->t[k][q] = 32768; }
                if (i) light_cost(l, s, a - SEG, a, z->each); /* warm up on the previous segment */
            }
            u64 L = light_cost(l, s, a, end, z->each);
            u64 best = COST_MAX;
            if (sound) {
                for (int k = 0; k < 3; k++) if (!g[k]) g[k] = sig_new(e);
                if (H) {
                    const u32 frame = (H->par & SIG_24 ? 3u : 2u) * (H->kind == SEG_STEREO ? 2 : 1);
                    const u32 ph = (u32)(((H->a > a ? H->a - a : frame - (a - H->a) % frame)) % frame);
                    kind = H->kind;
                    par = (H->par & (SIG_PHASE(1) - 1)) | SIG_PHASE(ph);
                    best = dry_cost(g[0], c, s, a, end, kind, par, 0);
                } else {
                    const u32 ph = d1 < d0 && d1 < d2 ? SIG_PHASE(1) : 0;
                    const u64 mono = dry_cost(g[0], c, s, a, end, SEG_MONO, ph, 0), st = dry_cost(g[1], c, s, a, end, SEG_STEREO, ph, 0);
                    const u32 w = ph ? 0 : row_width(z, s, a, end, W);
                    u64 img = COST_MAX;
                    if (w) img = dry_cost(g[2], c, s, a, end, SEG_MONO, w, i > i0 && w == W);
                    best = mono;
                    kind = SEG_MONO;
                    par = ph;
                    if (img < best - best / 200) { best = img; par = w; W = w; }
                    if (st < best - best / 200) { best = st; kind = SEG_STEREO; par = ph; }
                }
            }
            if (sound && !H && best < L - L / 32) {
                const u64 t = repeated_cost(z, s, a, end);
                if (t > raw / 8) L -= t;                 /* less: the plain background of a picture */
            }
            if (!(best < L - L / 32 && best < raw - raw / 100)) {
                par = 0;
                kind = L > raw - raw / 500 ? SEG_RAW : SEG_GEN;
            }
        }
        A->kind[i] = (u8)kind;
        A->par[i] = kind != SEG_GEN ? par : A->mixing ? layout(z, s, a, end) : 0;
    }
    sch_env_free(e);
}

void analyse(Env *e, int threads, Analysis *A) {
    A->err = 0;
    sch_parallel(threads, (int)((A->nseg + CHUNK - 1) / CHUNK), analyse_chunk, A);
    if (A->err) sch_fail(e, A->err);
    if (!A->mixing) return;
    /* a record length is only credible if most neighbouring segments agree */
    u32 *p = sch_alloc_raw(e, (A->nseg + 1) * sizeof *p);
    memcpy(p, A->par, A->nseg * sizeof *p);
    for (size_t i = 0; i < A->nseg; i++) {
        if (A->kind[i] != SEG_GEN || p[i] < 2 || p[i] > RECORD_MAX || hint_at(A->hints, i * SEG, min_sz((i + 1) * SEG, A->n))) continue;
        size_t same = 0, all = 0;
        for (size_t k = i > 4 ? i - 4 : 0; k <= i + 4 && k < A->nseg; k++)
            if (A->kind[k] == SEG_GEN && p[k] && p[k] < PAR_CODE) { all++; same += p[k] == p[i]; }
        if (same * 2 <= all) A->par[i] = 1;
    }
    sch_free(e, p);
}

/* ---------- sorted text ---------- */
/* Sorting codes prose and databases ten times as fast as the mixer, and as well if there is enough of them;
 * program sources, tables and markup need up to a third more space with it. So each megabyte is first compared
 * with what the fastest level makes of it, which rules out programs. Then a piece is coded with both; similar
 * neighbours share the answer. */
#if defined(FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION)
#define TEXT_MIN 1u                                     /* for small inputs, too */
#define TRIAL 1u
#else
#define TEXT_MIN 64u                                    /* segments: with less, the mixer needs less space */
#define TRIAL 8u                                        /* segments */
#endif
typedef struct { u32 sorted, ratio, like; int yes; } Trial;     /* bytes; compared with level 1, in percent; who is tested instead */
typedef struct { const Analysis *a; const u32 *seg; size_t cnt; Trial *trial; int full, tab_bits, err; } Trials;
/* Bytes that n segments in the middle of a chunk need if they are sorted. What they contain is left in s */
static u32 sorted_size(Env *e, const Trials *t, int j, u32 n, u8 *s, size_t *len, const u32 **from) {
    const size_t i0 = (size_t)j * CHUNK, cnt = min_sz(CHUNK, t->cnt - i0);
    const u32 *seg = *from = t->seg + i0 + (cnt - n) / 2;
    *len = 0;
    for (u32 i = 0; i < n; i++) {
        const size_t at = (size_t)seg[i] * SEG, l = min_sz(SEG, t->a->n - at);
        memcpy(s + *len, t->a->s + at, l);
        *len += l;
    }
    u8 *sorted = sch_alloc_raw(e, *len);
    u32 row[BWT_ROWS];
    Rc *c = sch_alloc(e, sizeof *c);
    bwt_sort(e, s, *len, sorted, row);
    rc_start_enc(c, e);
    bwt_code(e, c, sorted, *len);
    rc_finish(c);
    return (u32)c->out.n;
}
static void compare_with_lz(void *ctx, int j) {
    Trials *t = ctx;
    Trial *r = &t->trial[j];
    if (t->cnt - (size_t)j * CHUNK < TRIAL) return;     /* the rest at the end */
    Env env, *e = &env;
    sch_env_init(e);
    if (setjmp(e->jb)) { t->err = e->err; sch_env_free(e); return; }
    u8 *s = sch_alloc_raw(e, TRIAL * SEG + 8);
    Rc *c = sch_alloc(e, sizeof *c);
    size_t n;
    const u32 *seg;
    r->sorted = sorted_size(e, t, j, (TRIAL + 1) / 2, s, &n, &seg);
    rc_start_enc(c, e);
    lz_encode(e, c, s, n, 1);
    rc_finish(c);
    r->ratio = (u32)(r->sorted * 100ull / (c->out.n + 1));
    sch_env_free(e);
}
static void compare_with_mix(void *ctx, int j) {
    Trials *t = ctx;
    Trial *r = &t->trial[j];
    if (r->like != (u32)j) return;
    Env env, *e = &env;
    sch_env_init(e);
    if (setjmp(e->jb)) { t->err = e->err; sch_env_free(e); return; }
    u8 *s = sch_alloc_raw(e, TRIAL * SEG + 8);
    Rc *c = sch_alloc(e, sizeof *c);
    size_t n;
    const u32 *seg;
    const u64 sorted = sorted_size(e, t, j, TRIAL, s, &n, &seg);
    Mix *m = mix_new(e, n, t->full, t->tab_bits, 1);
    rc_start_enc(c, e);
    for (size_t i = 0; i < TRIAL; i++) mix_code(m, c, s, i * SEG, min_sz((i + 1) * SEG, n), t->a->par[seg[i]]);
    rc_finish(c);
    r->yes = sorted * 100 <= (u64)c->out.n * 110;
    sch_env_free(e);
}
void find_text(Env *e, int threads, Analysis *a, int full, int tab_bits) {
    u32 *seg = sch_alloc_raw(e, (a->nseg + 1) * sizeof *seg);
    Trials t = { a, seg, 0, NULL, full, tab_bits, 0 };
    for (size_t i = 0; i < a->nseg; i++) if (a->kind[i] == SEG_GEN && a->par[i] <= RECORD_MAX) seg[t.cnt++] = (u32)i;
    if (t.cnt >= TEXT_MIN) {
        const u32 chunks = (u32)((t.cnt + CHUNK - 1) / CHUNK);
        size_t found = 0;
        t.trial = sch_alloc(e, chunks * sizeof *t.trial);
        sch_parallel(threads, (int)chunks, compare_with_lz, &t);
        const Trial *last = NULL;
        for (u32 j = 0; j < chunks; j++) {
            Trial *r = &t.trial[j];
            r->like = ~0u;
            if (t.cnt - (size_t)j * CHUNK < TRIAL) { r->like = j ? t.trial[j - 1].like : ~0u; break; }
            if (r->ratio > 92) continue;
            const int near = last && r->ratio <= last->ratio + 5 && last->ratio <= r->ratio + 5 && r->sorted <= last->sorted / 4 * 5 && last->sorted <= r->sorted / 4 * 5;
            r->like = near ? last->like : j;
            if (!near) last = r;
        }
        if (!t.err) sch_parallel(threads, (int)chunks, compare_with_mix, &t);
        if (t.err) sch_fail(e, t.err);
#define IS_TEXT(i) (t.trial[(i) / CHUNK].like != ~0u && t.trial[t.trial[(i) / CHUNK].like].yes)
        for (size_t i = 0; i < t.cnt; i++) found += (size_t)IS_TEXT(i);
        for (size_t i = 0; i < t.cnt && found >= TEXT_MIN; i++) if (IS_TEXT(i)) { a->kind[seg[i]] = SEG_TEXT; a->par[seg[i]] = 0; }
#undef IS_TEXT
        sch_free(e, t.trial);
    }
    sch_free(e, seg);
}
