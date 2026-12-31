/* LZ77 with context-coded tokens, in the tradition of LZMA: repeated distances,
 * a 12-state history of token types, literals predicted from their context.
 * Copyright (c) 2026 Taiizor. MIT License. */
#include "lz.h"

#define LEN_MIN 2
#define LEN_MAX 273
#define LEN_COUNT (LEN_MAX - LEN_MIN + 1)
#define PS_MAX 4                        /* position classes (alignment) */

/* A lighter adaptive bit than Prob: speed matters more here */
typedef struct { u16 a, b; } Bit;
ALWAYS_INLINE int lz_bit(Rc *c, Bit *p, int bit, const int mode) {
    const u32 p1 = ((u32)p->a + p->b) >> 1;             /* stays well inside 1..65535 */
    bit = rc_bit_m(c, p1, bit, mode);
    if (bit) { p->a = (u16)(p->a + ((65535 - p->a) >> 4)); p->b = (u16)(p->b + ((65535 - p->b) >> 7)); }
    else { p->a = (u16)(p->a - (p->a >> 4)); p->b = (u16)(p->b - (p->b >> 7)); }
    return bit;
}
static u32 price(const Bit *p, int bit) { return rc_cost(((u32)p->a + p->b) >> 1, bit) >> 8; } /* 1/256 bit */

typedef struct { Bit choice, choice2, low[PS_MAX][8], mid[PS_MAX][8], high[256]; } LenModel;
typedef struct {
    Bit is_match[12][PS_MAX], is_rep[12], is_rep0[12], is_rep0_long[12][PS_MAX], is_rep1[12], is_rep2[12];
    LenModel len, rep_len;
    Bit slot[4][64], spec[14][32], align[16];
    Bit lit[256][256], matched[2][8][256];              /* order 1; right after a match */
} Lz;
typedef struct { u32 rep[4]; int state; } Hist;         /* rep: distance - 1 */

size_t lz_memory(void) { return 284560; }           /* sizeof(Lz); part of the output, see mix_memory */
typedef char lz_size_is_right[sizeof(Lz) == 284560 ? 1 : -1];

static Lz *lz_new(Env *e) {
    Lz *m = sch_alloc_raw(e, sizeof *m);
    Bit *p = (Bit *)(void *)m;
    for (size_t i = 0; i < sizeof *m / sizeof *p; i++) p[i].a = p[i].b = 32768;
    return m;
}

static int state_lit(int s) { return s < 4 ? 0 : s < 10 ? s - 3 : s - 6; }
static int state_match(int s) { return s < 7 ? 7 : 10; }
static int state_rep(int s) { return s < 7 ? 8 : 11; }
static int state_short(int s) { return s < 7 ? 9 : 11; }

ALWAYS_INLINE int tree(Rc *c, Bit *p, int nbits, int v, const int mode) {
    int r = 1;
    for (int b = nbits - 1; b >= 0; b--) r = r * 2 + lz_bit(c, &p[r], v >> b & 1, mode);
    return r - (1 << nbits);
}
ALWAYS_INLINE int code_len(Rc *c, LenModel *m, int ps, int v, const int mode) { /* v: length - LEN_MIN */
    if (!lz_bit(c, &m->choice, v >= 8, mode)) return tree(c, m->low[ps], 3, v, mode);
    if (!lz_bit(c, &m->choice2, v >= 16, mode)) return 8 + tree(c, m->mid[ps], 3, v - 8, mode);
    return 16 + tree(c, m->high, 8, v - 16, mode);
}
static int dist_slot(u32 d) { /* d: distance - 1 */
    if (d < 4) return (int)d;
    int n = ilog2_u32(d);
    return n * 2 + (int)(d >> (n - 1) & 1);
}
ALWAYS_INLINE u32 code_dist(Rc *c, Lz *m, int len, u32 d, const int mode) {
    const int ls = len - LEN_MIN < 3 ? len - LEN_MIN : 3;
    const int slot = tree(c, m->slot[ls], 6, mode == RC_DEC ? 0 : dist_slot(d), mode);
    if (slot < 4) return (u32)slot;
    const int extra = (slot >> 1) - 1;
    u32 v = (2u | (slot & 1)) << extra;
    if (slot < 14) return v | (u32)tree(c, m->spec[slot], extra, (int)(d & ((1u << extra) - 1)), mode);
    for (int b = extra - 1; b >= 4; b--) v |= (u32)rc_bit_m(c, 32768, (int)(d >> b & 1), mode) << b;
    return v | (u32)tree(c, m->align, 4, (int)(d & 15), mode);
}
/* After a match the byte at the old distance is a strong hint (it did not fit) */
ALWAYS_INLINE int code_lit(Rc *c, Lz *m, u32 c1, int state, u32 mb, int v, const int mode) {
    int r = 1, same = state >= 7;
    for (int b = 7; b >= 0; b--) {
        const int hint = (int)(mb >> b & 1);
        const int bit = lz_bit(c, same ? &m->matched[hint][c1 >> 5][r] : &m->lit[c1][r], v >> b & 1, mode);
        same &= bit == hint;
        r = r * 2 + bit;
    }
    return r & 255;
}

/* ---------- decoder ---------- */
void lz_decode(Env *e, Rc *c, u8 *s, size_t n) {
    Lz *m = lz_new(e);
    Hist h = { { 0, 0, 0, 0 }, 0 };
    const u32 pmask = (u32)rc_bit(c, 32768, 0) * 3;
    size_t pos = 0;
    while (pos < n) {
        const int ps = (int)(pos & pmask), st = h.state;
        if (!lz_bit(c, &m->is_match[st][ps], 0, RC_DEC)) {
            const u32 c1 = pos ? s[pos - 1] : 0, mb = st >= 7 ? s[pos - h.rep[0] - 1] : 0;
            s[pos++] = (u8)code_lit(c, m, c1, st, mb, 0, RC_DEC);
            h.state = state_lit(st);
            continue;
        }
        int len;
        if (!lz_bit(c, &m->is_rep[st], 0, RC_DEC)) {
            len = LEN_MIN + code_len(c, &m->len, ps, 0, RC_DEC);
            const u32 d = code_dist(c, m, len, 0, RC_DEC);
            h.rep[3] = h.rep[2]; h.rep[2] = h.rep[1]; h.rep[1] = h.rep[0]; h.rep[0] = d;
            h.state = state_match(st);
        } else if (!lz_bit(c, &m->is_rep0[st], 0, RC_DEC)) {
            if (!lz_bit(c, &m->is_rep0_long[st][ps], 0, RC_DEC)) { len = 1; h.state = state_short(st); }
            else { len = LEN_MIN + code_len(c, &m->rep_len, ps, 0, RC_DEC); h.state = state_rep(st); }
        } else {
            u32 d;
            if (!lz_bit(c, &m->is_rep1[st], 0, RC_DEC)) d = h.rep[1];
            else {
                if (!lz_bit(c, &m->is_rep2[st], 0, RC_DEC)) d = h.rep[2];
                else { d = h.rep[3]; h.rep[3] = h.rep[2]; }
                h.rep[2] = h.rep[1];
            }
            h.rep[1] = h.rep[0];
            h.rep[0] = d;
            len = LEN_MIN + code_len(c, &m->rep_len, ps, 0, RC_DEC);
            h.state = state_rep(st);
        }
        const size_t dist = (size_t)h.rep[0] + 1;
        if (dist > pos || (size_t)len > n - pos) CORRUPT(e);
        u8 *d = s + pos;
        const u8 *f = d - dist;
        if (dist >= (size_t)len) memcpy(d, f, (size_t)len);
        else for (int i = 0; i < len; i++) d[i] = f[i];
        pos += (size_t)len;
    }
    sch_free(e, m);
}

/* ---------- match finder: hash chains (efforts 1-3), binary trees (4-5) ---------- */
typedef struct { u32 len, dist; } Match;                /* dist: distance - 1 */
typedef struct {
    const u8 *s;
    size_t n, next;                                     /* next position to insert */
    u32 *h3, *h4, *chain;                               /* positions + 1; 0: empty */
    u32 *son;                                           /* tree: two children per position */
    int bits, depth, nice;
} Finder;
#define H3_BITS 14

static u32 hash4(const Finder *f, size_t i) { return le32(f->s + i) * 0x9E3779B1u >> (32 - f->bits); }
static u32 hash3(const Finder *f, size_t i) { return (le32(f->s + i) << 8) * 0x9E3779B1u >> (32 - H3_BITS); }
static void insert(Finder *f, size_t to) {
    for (; f->next < to; f->next++) {
        if (f->next + 4 > f->n) { f->next = to; return; }
        const u32 a = hash4(f, f->next);
        if (f->chain) f->chain[f->next] = f->h4[a];
        f->h4[a] = (u32)f->next + 1;
        if (f->h3) f->h3[hash3(f, f->next)] = (u32)f->next + 1;
    }
}
static u32 match_len(const u8 *a, const u8 *b, u32 max) {
    u32 l = 0;
    while (l < max && a[l] == b[l]) l++;
    return l;
}
/* One binary tree per hash value, sorted by the bytes that follow the positions. Position i becomes
 * the root. On the way down the tree is split into the smaller and the larger ones, and the matches
 * found are the most recent ones of increasing length. out NULL: insert only. Returns their number. */
static int tree_step(Finder *f, size_t i, u32 best, Match *out, int n) {
    const size_t left = f->n - i;
    if (left < 4) return n;
    const u8 *s = f->s, *t = s + i;
    const u32 max = (u32)min_sz(left, (size_t)f->nice), a = hash4(f, i);
    u32 cur = f->h4[a], *lo = f->son + 2 * i, *hi = lo + 1, l0 = 0, l1 = 0; /* l0, l1: common with neighbours */
    f->h4[a] = (u32)i + 1;
    if (f->h3) f->h3[hash3(f, i)] = (u32)i + 1;
    for (int k = f->depth; cur && k > 0; k--) {
        const u8 *b = s + cur - 1;
        u32 *pair = f->son + 2 * ((size_t)cur - 1), l = l0 < l1 ? l0 : l1;
        PREFETCH(pair);
        while (l < max && b[l] == t[l]) l++;
        if (out && l > best) {
            best = l;
            out[n].len = l == max ? match_len(b, t, (u32)min_sz(left, LEN_MAX)) : l;
            out[n++].dist = (u32)(i - cur);
        }
        if (l == max) { *lo = pair[0]; *hi = pair[1]; return n; } /* as good as equal: takes its place */
        if (b[l] < t[l]) { *lo = cur; lo = pair + 1; cur = *lo; l0 = l; }
        else { *hi = cur; hi = pair; cur = *hi; l1 = l; }
    }
    *lo = *hi = 0;
    return n;
}
/* All matches at i worth knowing, by increasing length. Returns their number. With trees, only once per i. */
static int find(Finder *f, size_t i, Match *out) {
    if (f->son) for (; f->next < i; f->next++) tree_step(f, f->next, 0, NULL, 0);
    else insert(f, i);
    const size_t left = f->n - i;
    if (left < 4) return 0;
    const u8 *s = f->s;
    const u32 max = (u32)min_sz(left, LEN_MAX);
    u32 best = 2;
    int n = 0;
    if (f->h3) {
        const u32 p = f->h3[hash3(f, i)];
        if (p && i - (p - 1) <= 1u << 16) {
            const u32 l = match_len(s + p - 1, s + i, max);
            if (l > best) { best = l; out[n].len = l; out[n++].dist = (u32)(i - p); }
        }
    }
    if (f->son) { f->next = i + 1; return tree_step(f, i, best, out, n); }
    u32 p = f->h4[hash4(f, i)];
    for (int k = f->depth; p && k > 0; k--) {
        const u8 *a = s + p - 1;
        if (best < max && a[best] == s[i + best]) {
            const u32 l = match_len(a, s + i, max);
            if (l > best) {
                best = l;
                out[n].len = l;
                out[n++].dist = (u32)(i - p);
                if (l >= (u32)f->nice) break;
            }
        }
        if (!f->chain) break;
        p = f->chain[p - 1];
    }
    return n;
}

/* ---------- encoder: tokens ---------- */
typedef struct { Env *e; Rc *c; Lz *m; const u8 *s; size_t n, pos; u32 pmask; Hist h; Finder f; } Enc;

static void put_lit(Enc *x) {
    const u8 *s = x->s;
    const size_t p = x->pos;
    const int st = x->h.state;
    lz_bit(x->c, &x->m->is_match[st][p & x->pmask], 0, RC_ENC);
    code_lit(x->c, x->m, p ? s[p - 1] : 0, st, st >= 7 ? s[p - x->h.rep[0] - 1] : 0, s[p], RC_ENC);
    x->h.state = state_lit(st);
    x->pos++;
}
/* r: 0..3 repeated distance, 4: new distance d */
static void put_match(Enc *x, int r, u32 len, u32 d) {
    Rc *c = x->c;
    Lz *m = x->m;
    Hist *h = &x->h;
    const int st = h->state, ps = (int)(x->pos & x->pmask);
    lz_bit(c, &m->is_match[st][ps], 1, RC_ENC);
    lz_bit(c, &m->is_rep[st], r < 4, RC_ENC);
    if (r == 4) {
        code_len(c, &m->len, ps, (int)len - LEN_MIN, RC_ENC);
        code_dist(c, m, (int)len, d, RC_ENC);
        h->rep[3] = h->rep[2]; h->rep[2] = h->rep[1]; h->rep[1] = h->rep[0]; h->rep[0] = d;
        h->state = state_match(st);
    } else {
        lz_bit(c, &m->is_rep0[st], r > 0, RC_ENC);
        if (r == 0) {
            lz_bit(c, &m->is_rep0_long[st][ps], len > 1, RC_ENC);
            if (len == 1) { h->state = state_short(st); x->pos++; return; }
        } else {
            lz_bit(c, &m->is_rep1[st], r > 1, RC_ENC);
            if (r > 1) lz_bit(c, &m->is_rep2[st], r > 2, RC_ENC);
            const u32 t = h->rep[r];
            for (int i = r; i > 0; i--) h->rep[i] = h->rep[i - 1];
            h->rep[0] = t;
        }
        code_len(c, &m->rep_len, ps, (int)len - LEN_MIN, RC_ENC);
        h->state = state_rep(st);
    }
    x->pos += len;
}

/* ---------- greedy / lazy parsing (efforts 1-3) ---------- */
static u32 best_rep(const Enc *x, size_t i, int *r) {
    const u32 max = (u32)min_sz(x->n - i, LEN_MAX);
    u32 best = 0;
    for (int k = 0; k < 4; k++) {
        const size_t d = (size_t)x->h.rep[k] + 1;
        if (d > i) continue;
        const u32 l = match_len(x->s + i - d, x->s + i, max);
        if (l >= 2 && l > best) { best = l; *r = k; }
    }
    return best;
}
static int far_too_short(u32 len, u32 d) { return (len == 3 && d >= 1u << 12) || (len == 4 && d >= 1u << 19); }

static Match longest(Finder *f, size_t i) {
    Match m[LEN_COUNT], none = { 0, 0 };
    const int k = find(f, i, m);
    return k ? m[k - 1] : none;
}
static void parse_fast(Enc *x, int lazy) {
    Match m, ahead = { 0, 0 };
    size_t known = x->n;                                /* `ahead` is the match at this position */
    u32 misses = 0;
    while (x->pos < x->n) {
        int r = 0;
        m = known == x->pos ? ahead : longest(&x->f, x->pos);
        u32 rl = best_rep(x, x->pos, &r), len = m.len, d = m.dist;
        if (len && far_too_short(len, d)) len = 0;
        if (rl && (rl + 1 >= len || (rl + 2 >= len && d >= 512) || (rl + 3 >= len && d >= 32768))) {
            put_match(x, r, rl, 0);
            misses = 0;
            continue;
        }
        if (!len) {
            /* incompressible data: look less and less often */
            size_t run = 1 + (misses++ >> 6);
            if (run > 16) run = 16;
            while (run-- && x->pos < x->n) put_lit(x);
            continue;
        }
        misses = 0;
        if (lazy && len < (u32)x->f.nice && x->pos + 1 < x->n) {
            int r2 = 0;
            known = x->pos + 1;
            ahead = longest(&x->f, known);
            const u32 rl2 = best_rep(x, known, &r2), len2 = ahead.len, d2 = ahead.dist;
            if (rl2 + 1 > len || len2 > len + 1 || (len2 > len && d2 <= d * 2) || (len2 == len && d2 < d >> 7)) { put_lit(x); continue; }
        }
        put_match(x, 4, len, d);
    }
}

/* ---------- optimal parsing (efforts 4-5): cheapest path through the next tokens ---------- */
#define OPT 4096
#define PRICE_REFRESH 2048
typedef struct { u32 cost, prev, len, dist; int rep; Hist h; } Node;
typedef struct {
    u32 len[2][PS_MAX][LEN_COUNT], slot[4][64], align[16], spec[14][32];
} Prices;

static u32 tree_price(const Bit *p, int nbits, int v) {
    u32 r = 1, t = 0;
    for (int b = nbits - 1; b >= 0; b--) { const int bit = v >> b & 1; t += price(&p[r], bit); r = r * 2 + (u32)bit; }
    return t;
}
static void fill_prices(const Enc *x, Prices *p) {
    const Lz *m = x->m;
    for (int k = 0; k < 2; k++) {
        const LenModel *l = k ? &m->rep_len : &m->len;
        const u32 c0 = price(&l->choice, 0), c1 = price(&l->choice, 1), c10 = c1 + price(&l->choice2, 0), c11 = c1 + price(&l->choice2, 1);
        for (u32 ps = 0; ps <= x->pmask; ps++) {
            for (int v = 0; v < 8; v++) {
                p->len[k][ps][v] = c0 + tree_price(l->low[ps], 3, v);
                p->len[k][ps][v + 8] = c10 + tree_price(l->mid[ps], 3, v);
            }
            for (int v = 16; v < LEN_COUNT; v++) p->len[k][ps][v] = ps ? p->len[k][0][v] : c11 + tree_price(l->high, 8, v - 16);
        }
    }
    for (int k = 0; k < 4; k++) for (int v = 0; v < 64; v++) p->slot[k][v] = tree_price(m->slot[k], 6, v) + (v >= 14 ? (u32)((v >> 1) - 5) * 256 : 0);
    for (int v = 0; v < 16; v++) p->align[v] = tree_price(m->align, 4, v);
    for (int k = 4; k < 14; k++) for (int v = 0; v < 1 << ((k >> 1) - 1); v++) p->spec[k][v] = tree_price(m->spec[k], (k >> 1) - 1, v);
}
static u32 lit_price(const Enc *x, size_t i, const Hist *h) {
    const u8 *s = x->s;
    const Lz *m = x->m;
    const u32 c1 = i ? s[i - 1] : 0, v = s[i], mb = h->state >= 7 ? s[i - h->rep[0] - 1] : 0;
    u32 r = 1, t = 0;
    int same = h->state >= 7;
    for (int b = 7; b >= 0; b--) {
        const int bit = (int)(v >> b & 1), hint = (int)(mb >> b & 1);
        t += price(same ? &m->matched[hint][c1 >> 5][r] : &m->lit[c1][r], bit);
        same &= bit == hint;
        r = r * 2 + (u32)bit;
    }
    return t;
}
static u32 dist_price(const Prices *p, u32 len, u32 d) {
    const int ls = len - LEN_MIN < 3 ? (int)(len - LEN_MIN) : 3, slot = dist_slot(d);
    u32 t = p->slot[ls][slot];
    if (slot >= 14) t += p->align[d & 15];
    else if (slot >= 4) t += p->spec[slot][d & ((1u << ((slot >> 1) - 1)) - 1)];
    return t;
}
static void relax(Node *o, u32 from, u32 to, u32 cost, u32 len, u32 dist, int rep, u32 *last) {
    while (*last < to) o[++*last].cost = ~0u;
    if (cost < o[to].cost) { o[to].cost = cost; o[to].prev = from; o[to].len = len; o[to].dist = dist; o[to].rep = rep; }
}

static void parse_optimal(Enc *x) {
    Node *o = sch_alloc_raw(x->e, (OPT + LEN_MAX + 1) * sizeof *o);
    Prices *pr = sch_alloc_raw(x->e, sizeof *pr);
    u32 *path = sch_alloc_raw(x->e, (OPT + LEN_MAX + 1) * sizeof *path);
    Match m[LEN_COUNT];
    const Lz *z = x->m;
    size_t refresh = 0;
    while (x->pos < x->n) {
        if (x->pos >= refresh) { fill_prices(x, pr); refresh = x->pos + PRICE_REFRESH; }
        const size_t base = x->pos;
        u32 last = 0, cur = 0;
        o[0].cost = 0;
        o[0].h = x->h;
        for (;; cur++) {
            Node *q = &o[cur];
            if (cur) { /* history after the best way to get here */
                const Node *f = &o[q->prev];
                q->h = f->h;
                if (q->rep < 0) q->h.state = state_lit(f->h.state);
                else if (q->rep == 4) {
                    q->h.rep[3] = f->h.rep[2]; q->h.rep[2] = f->h.rep[1]; q->h.rep[1] = f->h.rep[0]; q->h.rep[0] = q->dist;
                    q->h.state = state_match(f->h.state);
                } else if (q->len == 1) q->h.state = state_short(f->h.state);
                else {
                    for (int i = q->rep; i > 0; i--) q->h.rep[i] = f->h.rep[i - 1];
                    q->h.rep[0] = f->h.rep[q->rep];
                    q->h.state = state_rep(f->h.state);
                }
            }
            const size_t i = base + cur;
            if ((cur && cur == last && cur >= 64) || cur >= OPT || i >= x->n) break;
            const int st = q->h.state, ps = (int)(i & x->pmask);
            const u32 left = (u32)min_sz(x->n - i, LEN_MAX);
            const int k = find(&x->f, i, m);

            if (k && m[k - 1].len >= (u32)x->f.nice) { /* long match: take it and stop looking */
                relax(o, cur, cur + m[k - 1].len, 0, m[k - 1].len, m[k - 1].dist, 4, &last);
                cur += m[k - 1].len;
                goto found;
            }
            const u32 pm = q->cost + price(&z->is_match[st][ps], 1), prep = pm + price(&z->is_rep[st], 1), pnew = pm + price(&z->is_rep[st], 0);
            relax(o, cur, cur + 1, q->cost + price(&z->is_match[st][ps], 0) + lit_price(x, i, &q->h), 1, 0, -1, &last);
            for (int r = 0; r < 4; r++) {
                const size_t d = (size_t)q->h.rep[r] + 1;
                if (d > i || x->s[i - d] != x->s[i]) continue;
                u32 p = prep + price(&z->is_rep0[st], r > 0);
                if (r == 0) {
                    relax(o, cur, cur + 1, p + price(&z->is_rep0_long[st][ps], 0), 1, 0, 0, &last);
                    p += price(&z->is_rep0_long[st][ps], 1);
                } else {
                    p += price(&z->is_rep1[st], r > 1);
                    if (r > 1) p += price(&z->is_rep2[st], r > 2);
                }
                const u32 l = match_len(x->s + i - d, x->s + i, left);
                if (l >= (u32)x->f.nice) { /* long enough: take it and stop looking */
                    relax(o, cur, cur + l, 0, l, 0, r, &last);
                    cur += l;
                    goto found;
                }
                for (u32 j = 2; j <= l; j++) relax(o, cur, cur + j, p + pr->len[1][ps][j - LEN_MIN], j, 0, r, &last);
            }
            for (u32 j = 3, a = 0; (int)a < k; a++)
                for (; j <= m[a].len; j++) relax(o, cur, cur + j, pnew + pr->len[0][ps][j - LEN_MIN] + dist_price(pr, j, m[a].dist), j, m[a].dist, 4, &last);
        }
    found:;
        u32 np = 0;
        for (u32 t = cur; t; t = o[t].prev) path[np++] = t;
        while (np--) {
            const Node *q = &o[path[np]];
            if (q->rep < 0) put_lit(x);
            else put_match(x, q->rep, q->len, q->dist);
        }
    }
    sch_free(x->e, path);
    sch_free(x->e, pr);
    sch_free(x->e, o);
}

void lz_encode(Env *e, Rc *c, const u8 *s, size_t n, int effort) {
    static const struct { short depth, nice; u8 bits, h3, lazy, opt; /* and trees */ } cfg[6] = {
        { 1, 32, 16, 0, 0, 0 }, { 1, 32, 16, 0, 0, 0 }, { 6, 48, 17, 1, 1, 0 },
        { 32, 96, 18, 1, 1, 0 }, { 12, 64, 19, 1, 0, 1 }, { 48, 200, 20, 1, 0, 1 },
    };
    Enc x = { e, c, lz_new(e), s, n, 0, 0, { { 0, 0, 0, 0 }, 0 }, { s, n, 0, NULL, NULL, NULL, NULL, 0, 0, 0 } };
    size_t text = 0, step = n / 4096 + 1, seen = 0;
    for (size_t i = 0; i < n; i += step, seen++) text += (s[i] >= 32 && s[i] < 127) || s[i] == 10 || s[i] == 13 || s[i] == 9;
    x.pmask = text * 10 < seen * 8 ? 3 : 0;             /* binary data is often aligned to 4 bytes */
    rc_bit(c, 32768, x.pmask != 0);
    int bits = cfg[effort].bits;
    while (bits > 10 && (size_t)1 << (bits - 1) > n) bits--;
    x.f.bits = bits;
    x.f.depth = cfg[effort].depth;
    x.f.nice = cfg[effort].nice;
    x.f.h4 = sch_alloc(e, sizeof(u32) << bits);
    if (cfg[effort].h3) x.f.h3 = sch_alloc(e, sizeof(u32) << H3_BITS);
    if (cfg[effort].opt) x.f.son = sch_alloc_raw(e, n * 2 * sizeof(u32) + 8);
    else if (cfg[effort].depth > 1) x.f.chain = sch_alloc_raw(e, n * sizeof(u32) + 4);
    if (cfg[effort].opt) parse_optimal(&x);
    else parse_fast(&x, cfg[effort].lazy);
    sch_free(e, x.f.h4);
    sch_free(e, x.f.h3);
    sch_free(e, x.f.chain);
    sch_free(e, x.f.son);
    sch_free(e, x.m);
}
