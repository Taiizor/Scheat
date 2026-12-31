/* Deflate: decode a stream, predict its encoder, rebuild it bit for bit.
 * Copyright (c) 2026 Taiizor. MIT License. */
#include "deflate.h"

static const u16 LBASE[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
static const u8 LEXT[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const u16 DBASE[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
static const u8 DEXT[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };
static const u8 BLORD[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
static int len_sym(u32 l) {
    int i = 28;
    while (LBASE[i] > l) i--;
    return i;
}
static int dist_sym(u32 d) {
    if (d < 5) return (int)d - 1;
    int n = ilog2_u32(d - 1);
    return n * 2 + (int)((d - 1) >> (n - 1) & 1);
}

/* ---------- Huffman ---------- */
#define TBITS 15
/* Decoding table: 15 bits of input -> symbol << 4 | length; 0 for an invalid set of lengths */
static int huff_table(u16 *t, const u8 *len, int n) {
    u32 cnt[16] = { 0 }, next[16], code = 0, used = 0, total = 0;
    for (int i = 0; i < n; i++) cnt[len[i]]++;
    cnt[0] = 0;
    for (int b = 1; b < 16; b++) {
        code = (code + cnt[b - 1]) << 1;
        next[b] = code;
        used += cnt[b] << (15 - b);
        total += cnt[b];
    }
    if (used > 1u << 15) return 0;
    if (used < 1u << 15 && !(total <= 1 && cnt[1] == total)) return 0; /* incomplete: only a single code may be */
    memset(t, 0, sizeof(u16) << TBITS);
    for (int i = 0; i < n; i++) {
        const int l = len[i];
        if (!l) continue;
        u32 c = next[l]++, r = 0;
        for (int b = 0; b < l; b++) r |= (c >> b & 1) << (l - 1 - b);
        for (; r < 1u << TBITS; r += 1u << l) t[r] = (u16)(i << 4 | l);
    }
    return 1;
}
static void huff_codes(u16 *out, const u8 *len, int n) {
    u32 cnt[16] = { 0 }, next[16], code = 0;
    for (int i = 0; i < n; i++) cnt[len[i]]++;
    cnt[0] = 0;
    for (int b = 1; b < 16; b++) { code = (code + cnt[b - 1]) << 1; next[b] = code; }
    for (int i = 0; i < n; i++) {
        u32 c = len[i] ? next[len[i]]++ : 0, r = 0;
        for (int b = 0; b < len[i]; b++) r |= (c >> b & 1) << (len[i] - 1 - b);
        out[i] = (u16)r;
    }
}
static void fixed_lens(u8 *l, u8 *d) {
    for (int i = 0; i < 288; i++) l[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
    memset(d, 5, 32);
}

/* Build code lengths exactly the way zlib does, ties included. Returns the largest used symbol. */
static int zlib_tree(const u32 *freq0, int elems, int maxlen, u8 *len) {
    enum { HS = 573 };
    u32 freq[HS] = {0};
    int heap[HS + 1], dad[HS] = {0}, bl[HS] = {0}, n = 0, hm = HS, mc = -1, over = 0, cnt[16] = {0};
    u8 depth[HS] = {0};
    memcpy(freq, freq0, (size_t)elems * sizeof *freq);
#define SMALLER(a, b) (freq[a] < freq[b] || (freq[a] == freq[b] && depth[a] <= depth[b]))
#define DOWN(k0) do { int k = k0, v = heap[k], j = k * 2; \
        while (j <= n) { if (j < n && SMALLER(heap[j + 1], heap[j])) j++; \
            if (SMALLER(v, heap[j])) { break; } heap[k] = heap[j]; k = j; j *= 2; } heap[k] = v; } while (0)
    for (int i = 0; i < elems; i++) if (freq[i]) heap[++n] = mc = i;
    while (n < 2) { int v = heap[++n] = mc < 2 ? ++mc : 0; freq[v] = 1; }
    for (int i = n / 2; i >= 1; i--) DOWN(i);
    int node = elems;
    do {
        int a = heap[1], b;
        heap[1] = heap[n--];
        DOWN(1);
        b = heap[1];
        heap[--hm] = a;
        heap[--hm] = b;
        freq[node] = freq[a] + freq[b];
        depth[node] = (u8)((depth[a] >= depth[b] ? depth[a] : depth[b]) + 1);
        dad[a] = dad[b] = node;
        heap[1] = node++;
        DOWN(1);
    } while (n >= 2);
    heap[--hm] = heap[1];
    int h;
    for (h = hm + 1; h < HS; h++) {
        int v = heap[h], b = bl[dad[v]] + 1;
        if (b > maxlen) { b = maxlen; over++; }
        bl[v] = b;
        if (v <= mc) cnt[b]++;
    }
    if (over) {
        do {
            int b = maxlen - 1;
            while (!cnt[b]) b--;
            cnt[b]--;
            cnt[b + 1] += 2;
            cnt[maxlen]--;
            over -= 2;
        } while (over > 0);
        for (int b = maxlen; b; b--)
            for (int k = cnt[b]; k;) {
                int v = heap[--h];
                if (v <= mc) { bl[v] = b; k--; }
            }
    }
    for (int i = 0; i < elems; i++) len[i] = (u8)bl[i];
    return mc;
#undef SMALLER
#undef DOWN
}

/* Write a dynamic block header the way zlib does. Returns its size in bits. */
static size_t zlib_header(BitW *w, const u8 *ll, int lm, const u8 *dl, int dm) {
    u8 sym[640], ext[640], bl[19];
    u32 f[19] = {0};
    int n = 0;
    for (int t = 0; t < 2; t++) {
        const u8 *a = t ? dl : ll;
        int mc = t ? dm : lm, prev = -1, next = a[0], cnt = 0, maxc = 7, minc = 4;
        if (!next) { maxc = 138; minc = 3; }
        for (int i = 0; i <= mc; i++) {
            int cur = next;
            next = i < mc ? a[i + 1] : 255;
            if (++cnt < maxc && cur == next) continue;
            if (cnt < minc) while (cnt--) { sym[n] = (u8)cur; ext[n++] = 0; }
            else if (cur) {
                if (cur != prev) { sym[n] = (u8)cur; ext[n++] = 0; cnt--; }
                sym[n] = 16; ext[n++] = (u8)(cnt - 3);
            } else if (cnt <= 10) { sym[n] = 17; ext[n++] = (u8)(cnt - 3); }
            else { sym[n] = 18; ext[n++] = (u8)(cnt - 11); }
            cnt = 0;
            prev = cur;
            if (!next) { maxc = 138; minc = 3; }
            else if (cur == next) { maxc = 6; minc = 3; }
            else { maxc = 7; minc = 4; }
        }
    }
    for (int i = 0; i < n; i++) f[sym[i]]++;
    zlib_tree(f, 19, 7, bl);
    int m = 18;
    while (m >= 3 && !bl[BLORD[m]]) m--;
    size_t total = 14 + 3 * (size_t)(m + 1);
    for (int i = 0; i < n; i++) total += bl[sym[i]] + (sym[i] == 16 ? 2u : sym[i] == 17 ? 3u : sym[i] == 18 ? 7u : 0u);
    if (!w) return total;
    u16 code[19];
    huff_codes(code, bl, 19);
    bw_put(w, (u32)(lm + 1 - 257), 5);
    bw_put(w, (u32)dm, 5);
    bw_put(w, (u32)(m + 1 - 4), 4);
    for (int i = 0; i <= m; i++) bw_put(w, bl[BLORD[i]], 3);
    for (int i = 0; i < n; i++) {
        bw_put(w, code[sym[i]], bl[sym[i]]);
        if (sym[i] >= 16) bw_put(w, ext[i], sym[i] == 16 ? 2 : sym[i] == 17 ? 3 : 7);
    }
    return total;
}


struct Df {
    Env *e;
    u16 hdr_t[1 << TBITS], lit_t[1 << TBITS], dist_t[1 << TBITS];
    u16 fixlit_t[1 << TBITS], fixdist_t[1 << TBITS];        /* for the fixed code, built once: random data often asks for it */
    int fixed;
    /* predictor: zlib's hash chains. Positions are offset by `base`, so that
     * entries of earlier streams expire without clearing the tables. */
    u32 head[1 << 16], prev[1 << 15];
    const u8 *s;
    size_t n, ins, cpos;                        /* cpos: position of the match found in advance */
    u32 base, maxd, ctok, mask;
    int shift;
    struct { short good, lazy, nice, chain; u8 slow, mem, filt, rle; } p;
    u32 *tok; size_t tcap;
};
Df *df_new(Env *e) {
    Df *d = sch_alloc(e, sizeof *d);
    d->e = e;
    return d;
}
#define GROW(p, n, cap, want) do { if ((n) + (want) > (cap)) { \
        (cap) = ((cap) + (want)) * 2; \
        (p) = sch_grow(d->e, (p), (cap) * sizeof *(p)); } } while (0)

static int read_header(Df *d, BitR *r, u8 *ll, u8 *dl) {
    u16 *t = d->hdr_t;
    const int hl = (int)br_get(r, 5) + 257, hd = (int)br_get(r, 5) + 1, hc = (int)br_get(r, 4) + 4;
    u8 bl[19] = { 0 }, all[320] = { 0 };
    if (hl > 286 || hd > 30) return 0;
    for (int i = 0; i < hc; i++) bl[BLORD[i]] = (u8)br_get(r, 3);
    if (r->bad || !huff_table(t, bl, 19)) return 0;
    for (int i = 0; i < hl + hd;) {
        const u32 x = t[br_peek(r, TBITS)];
        if (!x) return 0;
        r->pos += x & 15;
        int s = (int)(x >> 4), v = 0, c = 1;
        if (s < 16) v = s;
        else if (s == 16) { if (!i) return 0; v = all[i - 1]; c = 3 + (int)br_get(r, 2); }
        else c = s == 17 ? 3 + (int)br_get(r, 3) : 11 + (int)br_get(r, 7);
        if (r->bad || i + c > hl + hd) return 0;
        while (c--) all[i++] = (u8)v;
    }
    memset(ll, 0, 288);
    memset(dl, 0, 32);
    memcpy(ll, all, (size_t)hl);
    memcpy(dl, all + hl, (size_t)hd);
    return ll[256] != 0;
}

int df_parse(Df *d, DfParsed *P, const u8 *b, size_t n, size_t max_raw) {
    BitR r = { b, n, 0, 0 };
    P->n = P->nt = P->nb = 0;
    for (int fin = 0; !fin;) {
        DfBlock k = { 0, 0, 0, 0, 0, 0 };
        fin = k.final = (int)br_get(&r, 1);
        k.type = (int)br_get(&r, 2);
        if (r.bad || k.type == 3) return 0;
        if (k.type == 0) {
            const u32 pad = br_peek(&r, (int)(-r.pos & 7));
            r.pos = (r.pos + 7) & ~(size_t)7;
            const u32 l = br_get(&r, 16), c = br_get(&r, 16);
            const size_t i = r.pos >> 3;
            if (r.bad || pad || (l ^ c) != 0xffff || l > n - i || l > max_raw - P->n) return 0;
            GROW(P->raw, P->n, P->rcap, l + 1u);
            memcpy(P->raw + P->n, b + i, l);
            P->n += l;
            r.pos += (size_t)l * 8;
            k.stored = l;
        } else {
            u8 ll[288], dl[32];
            const u16 *lit = d->lit_t, *dist = d->dist_t;
            k.hbit = r.pos;
            if (k.type == 1) {
                if (!d->fixed) {
                    fixed_lens(ll, dl);
                    huff_table(d->fixlit_t, ll, 288);
                    huff_table(d->fixdist_t, dl, 32);
                    d->fixed = 1;
                }
                lit = d->fixlit_t;
                dist = d->fixdist_t;
            } else if (!read_header(d, &r, ll, dl) || !huff_table(d->lit_t, ll, 288) || !huff_table(d->dist_t, dl, 32)) return 0;
            k.hlen = r.pos - k.hbit;
            for (;;) {
                u32 x = lit[br_peek(&r, TBITS)];
                if (!x) return 0;
                r.pos += x & 15;
                const u32 s = x >> 4;
                if (s == 256) break;
                if (r.pos > n * 8 || s > 285) return 0;
                GROW(P->tok, P->nt, P->tcap, 1);
                GROW(P->raw, P->n, P->rcap, 260);
                if (s < 256) { P->raw[P->n++] = (u8)s; P->tok[P->nt++] = 0; }
                else {
                    const u32 l = LBASE[s - 257] + br_get(&r, LEXT[s - 257]);
                    x = dist[br_peek(&r, TBITS)];
                    if (!x || x >> 4 > 29) return 0;
                    r.pos += x & 15;
                    const u32 dd = DBASE[x >> 4] + br_get(&r, DEXT[x >> 4]);
                    if (dd > P->n || r.bad) return 0;
                    for (u32 i = 0; i < l; i++, P->n++) P->raw[P->n] = P->raw[P->n - dd];
                    P->tok[P->nt++] = l << 16 | dd;
                }
                k.ntok++;
                if (P->n > max_raw) return 0;
            }
            if (r.bad || r.pos > n * 8) return 0;
        }
        GROW(P->blk, P->nb, P->bcap, 1);
        P->blk[P->nb++] = k;
    }
    if (br_peek(&r, (int)(-r.pos & 7))) return 0; /* padding must be zero */
    P->used = (r.pos + 7) >> 3;
    return 1;
}
void df_parsed_free(Env *e, DfParsed *p) {
    sch_free(e, p->raw);
    sch_free(e, p->tok);
    sch_free(e, p->blk);
    memset(p, 0, sizeof *p);
}

/* ---------- predicting the decisions ---------- */
/* zlib's levels with both memory settings, its filtered / RLE / Huffman-only
 * strategies, and a few generic searches for other encoders.
 * Columns: good, lazy, nice, chain (zlib's configuration table); lazy matching;
 * memLevel; Z_FILTERED; 1: Z_RLE, 2: Z_HUFFMAN_ONLY. The index is part of the format. */
static const short PRESET[][8] = {
    { 8, 16, 128, 128, 1, 8, 0, 0 }, { 32, 258, 258, 4096, 1, 8, 0, 0 }, { 4, 4, 8, 4, 0, 8, 0, 0 }, { 8, 16, 32, 32, 1, 8, 0, 0 },
    { 4, 5, 16, 8, 0, 8, 0, 0 }, { 4, 6, 32, 32, 0, 8, 0, 0 }, { 4, 4, 16, 16, 1, 8, 0, 0 }, { 8, 32, 128, 256, 1, 8, 0, 0 },
    { 32, 128, 258, 1024, 1, 8, 0, 0 }, { 8, 16, 128, 128, 1, 9, 0, 0 }, { 32, 258, 258, 4096, 1, 9, 0, 0 }, { 4, 4, 8, 4, 0, 9, 0, 0 },
    { 8, 16, 32, 32, 1, 9, 0, 0 }, { 4, 5, 16, 8, 0, 9, 0, 0 }, { 4, 6, 32, 32, 0, 9, 0, 0 }, { 4, 4, 16, 16, 1, 9, 0, 0 },
    { 8, 32, 128, 256, 1, 9, 0, 0 }, { 32, 128, 258, 1024, 1, 9, 0, 0 }, { 8, 16, 128, 128, 1, 8, 1, 0 }, { 32, 258, 258, 4096, 1, 8, 1, 0 },
    { 8, 16, 32, 32, 1, 8, 1, 0 }, { 4, 4, 16, 16, 1, 8, 1, 0 }, { 8, 32, 128, 256, 1, 8, 1, 0 }, { 32, 128, 258, 1024, 1, 8, 1, 0 },
    { 8, 16, 128, 128, 1, 9, 1, 0 }, { 32, 258, 258, 4096, 1, 9, 1, 0 }, { 8, 16, 32, 32, 1, 9, 1, 0 }, { 4, 4, 16, 16, 1, 9, 1, 0 },
    { 8, 32, 128, 256, 1, 9, 1, 0 }, { 32, 128, 258, 1024, 1, 9, 1, 0 }, { 0, 0, 0, 0, 0, 8, 0, 1 }, { 0, 0, 0, 0, 0, 8, 0, 2 },
    { 258, 258, 258, 4096, 0, 9, 0, 0 }, { 258, 258, 258, 4096, 1, 9, 0, 0 }, { 4, 258, 258, 16, 1, 9, 0, 0 }, { 4, 258, 258, 64, 1, 9, 0, 0 },
};
#define NPRESET (int)(sizeof PRESET / sizeof *PRESET)
int df_preset_ok(int preset) { return preset >= 0 && preset < NPRESET; }

static void pred_start(Df *q, const u8 *s, size_t n, int preset, int wbits) {
    if (q->base > 3000000000u || !q->base) { memset(q->head, 0, sizeof q->head); q->base = 1; }
    q->s = s;
    q->n = n;
    q->ins = 0;
    q->cpos = (size_t)-1;
    q->maxd = (1u << wbits) - 262;
    const short *p = PRESET[preset];
    q->p.good = p[0]; q->p.lazy = p[1]; q->p.nice = p[2]; q->p.chain = p[3];
    q->p.slow = (u8)p[4]; q->p.mem = (u8)p[5]; q->p.filt = (u8)p[6]; q->p.rle = (u8)p[7];
    q->shift = q->p.mem == 9 ? 6 : 5;
    q->mask = q->p.mem == 9 ? 65535 : 32767;
}
static void pred_end(Df *q) { q->base += (u32)q->n + 1; }
static inline u32 pred_hash(const Df *q, size_t i) {
    return ((u32)q->s[i] << (2 * q->shift) ^ (u32)q->s[i + 1] << q->shift ^ q->s[i + 2]) & q->mask;
}
static void pred_insert(Df *q, size_t to) {
    for (; q->ins < to; q->ins++)
        if (q->ins + 2 < q->n) {
            const u32 h = pred_hash(q, q->ins);
            q->prev[q->ins & 32767] = q->head[h];
            q->head[h] = q->base + (u32)q->ins;
        }
}
/* longest match at i if longer than best, else 0 (mirrors zlib's longest_match) */
static u32 pred_search(const Df *q, size_t i, int best) {
    const size_t look = q->n - i;
    if (look < 3) return 0;
    const u8 *s = q->s + i;
    const int maxl = look < 258 ? (int)look : 258, nice = q->p.nice < maxl ? q->p.nice : maxl;
    int chain = best >= q->p.good ? q->p.chain >> 2 : q->p.chain;
    /* the first candidate may be maxd away, later ones must be closer; position 0 is never matched */
    const u32 here = q->base + (u32)i, lim = i > q->maxd ? here - q->maxd : q->base;
    u32 c = q->head[pred_hash(q, i)], bd = 0;
    if (best >= maxl || c <= q->base || here - c > q->maxd) return 0;
    for (;;) {
        const u8 *m = s - (here - c);
        if (m[best] == s[best] && m[0] == s[0]) {
            int l = 0;
            while (l < maxl && m[l] == s[l]) l++;
            if (l > best) { best = l; bd = here - c; if (l >= nice) break; }
        }
        const u32 nx = q->prev[(c - q->base) & 32767];
        if (nx <= lim || nx >= c || --chain <= 0) break;
        c = nx;
    }
    if (!bd) return 0;
    if (q->p.slow && best <= 5 && (q->p.filt || (best == 3 && bd > 4096))) return 0;
    return (u32)best << 16 | bd;
}
static u32 pred_next(Df *q, size_t i) {
    if (q->p.rle) {
        if (q->p.rle == 2 || !i) return 0;
        u32 l = 0;
        while (l < 258 && i + l < q->n && q->s[i + l] == q->s[i - 1]) l++;
        return l >= 3 ? l << 16 | 1 : 0;
    }
    pred_insert(q, i);
    const u32 t = q->cpos == i ? q->ctok : pred_search(q, i, 2);
    if (!q->p.slow || !t) return t;
    const int l = (int)(t >> 16);
    if (l >= q->p.lazy) return t;
    pred_insert(q, i + 1);
    const u32 t2 = i + 1 < q->n ? pred_search(q, i + 1, l) : 0;
    if (!t2) return t;
    q->cpos = i + 1;
    q->ctok = t2;
    return 0;
}
static void pred_take(Df *q, size_t i, u32 tok) { /* fast levels do not index the inside of long matches */
    const int l = tok ? (int)(tok >> 16) : 1;
    if (!q->p.slow && !q->p.rle && l > q->p.lazy) { pred_insert(q, i + 1); q->ins = i + (size_t)l; }
}

int df_guess(Df *q, const DfParsed *P, int wbits, int first) {
    int best = first;
    size_t bm = (size_t)-1;
    const size_t lim = min_sz(P->nt, 4000);
    for (int k = -1; k < NPRESET; k++) {
        const int preset = k < 0 ? first : k;
        if (k == first) continue;
        size_t i = 0, bad = 0, ti = 0;
        pred_start(q, P->raw, P->n, preset, wbits);
        for (size_t b = 0; b < P->nb && ti < lim && bad < bm; b++) {
            i += P->blk[b].stored;
            for (u32 j = 0; j < P->blk[b].ntok && ti < lim && bad < bm; j++) {
                const u32 t = P->tok[ti++];
                bad += pred_next(q, i) != t;
                pred_take(q, i, t);
                i += t ? t >> 16 : 1;
            }
        }
        pred_end(q);
        if (bad < bm) { bm = bad; best = preset; }
        if (!bm) break;
    }
    return best;
}

/* ---------- coding the decisions ---------- */
struct DfModel {
    Prob hit[10][16], lit[3], same_dist, len[256], dist_bits[16], dist_top[16], type[4][4], fin, same_nt, hdr;
    NumModel nt, hlen;
};
DfModel *df_model_new(Env *e) {
    DfModel *m = sch_alloc(e, sizeof *m);
    prob_init((Prob *)(void *)m, sizeof *m / sizeof(Prob));
    return m;
}
void df_model_copy(DfModel *to, const DfModel *from) { *to = *from; }

void df_code(Df *d, DfModel *m, Rc *c, const u8 *raw, size_t n, int preset, int wbits,
             const DfParsed *P, const u8 *src, BitW *w) {
    Env *e = d->e;
    size_t i = 0, bi = 0, ti = 0;
    u32 last_nt = 16383, hist = 0;
    int last_type = 3, fin = 0;
    pred_start(d, raw, n, preset, wbits);
    while (!fin) {
        const DfBlock *B = P ? &P->blk[bi++] : NULL;
        fin = rc_prob(c, &m->fin, B ? B->final : 0);
        int type = rc_prob(c, &m->type[last_type][0], B ? B->type >> 1 : 0) * 2;
        type |= rc_prob(c, &m->type[last_type][1 + (type >> 1)], B ? B->type & 1 : 0);
        if (type == 3) CORRUPT(e);
        last_type = type;
        if (w) { bw_put(w, (u32)fin, 1); bw_put(w, (u32)type, 2); }
        if (!type) {
            const u32 l = rc_bits(c, 16, B ? B->stored : 0);
            if (l > n - i) CORRUPT(e);
            if (w) {
                bw_align(w);
                bw_put(w, l, 16);
                bw_put(w, l ^ 0xffff, 16);
                buf_put(&w->out, raw + i, l);
            }
            i += l;
            if (fin && i != n) CORRUPT(e);
            continue;
        }
        u32 nt = 0, want = 0, lf[286] = { 0 }, df[30] = { 0 };
        lf[256] = 1;
        if (!fin) {
            const int same = rc_prob(c, &m->same_nt, B ? B->ntok == last_nt : 0);
            want = same ? last_nt : rc_num(c, &m->nt, B ? B->ntok : 0);
            last_nt = want;
        }
        while (fin ? i < n : nt < want) {
            if (i >= n) CORRUPT(e);
            const u32 g = pred_next(d, i), gl = g >> 16;
            u32 t = P ? P->tok[ti++] : 0;
            const int k = !g ? 0 : gl < 8 ? (int)gl - 2 : gl < 16 ? 6 : gl < 32 ? 7 : gl < 258 ? 8 : 9;
            const int ok = rc_prob(c, &m->hit[k][hist & 15], t == g);
            hist = hist * 2 + (u32)!ok;
            if (ok) t = g;
            else if (g && rc_prob(c, &m->lit[gl < 5 ? 0 : gl < 16 ? 1 : 2], !t)) t = 0;
            else {
                const u32 l = 3 + (u32)rc_tree(c, m->len, 8, P ? (int)(t >> 16) - 3 : 0);
                u32 dd;
                if (g && rc_prob(c, &m->same_dist, (t & 65535) == (g & 65535))) dd = g & 65535;
                else {
                    const u32 v = P ? (t & 65535) - 1 : 0;
                    int nb = v ? ilog2_u32(v) + 1 : 0;
                    nb = rc_tree(c, m->dist_bits, 4, nb);
                    dd = nb > 0;
                    if (nb > 1) dd = dd * 2 + (u32)rc_prob(c, &m->dist_top[nb], (int)(v >> (nb - 2) & 1));
                    if (nb > 2) dd = dd << (nb - 2) | rc_bits(c, nb - 2, v & ((1u << (nb - 2)) - 1));
                    dd++;
                }
                if (l > n - i || dd > i || dd > 32768) CORRUPT(e);
                t = l << 16 | dd;
                if (!P) for (u32 x = 0; x < l; x++) if (raw[i + x] != raw[i + x - dd]) CORRUPT(e);
            }
            pred_take(d, i, t);
            GROW(d->tok, nt, d->tcap, 1);
            d->tok[nt++] = t;
            if (t) { lf[257 + len_sym(t >> 16)]++; df[dist_sym(t & 65535)]++; i += t >> 16; }
            else lf[raw[i++]]++;
        }
        /* Huffman codes: would zlib have built them like this? If not, keep the header bits. */
        u8 ll[288] = { 0 }, dl[32] = { 0 };
        if (type == 2) {
            BitW h = { { NULL, 0, 0, 0, e }, 0, 0 };
            const int lm = zlib_tree(lf, 286, 15, ll), dm = zlib_tree(df, 30, 15, dl);
            size_t hl = zlib_header(&h, ll, lm, dl, dm);
            bw_align(&h);
            BitR a = { src, B ? (B->hbit + B->hlen + 7) >> 3 : 0, B ? B->hbit : 0, 0 };
            int same = 0;
            if (B && B->hlen == hl) {
                BitR z = { h.out.b, h.out.n, 0, 0 };
                same = 1;
                for (size_t k = 0; k < hl && same; k++) same = br_get(&a, 1) == br_get(&z, 1);
                a.pos = B->hbit;
            }
            if (!rc_prob(c, &m->hdr, same)) {
                hl = rc_num(c, &m->hlen, B ? (u32)B->hlen : 0);
                if (hl > 5000) CORRUPT(e);
                h.out.n = 0;
                for (size_t k = 0; k < hl; k++) bw_put(&h, rc_bits(c, 1, B ? br_get(&a, 1) : 0), 1);
                bw_align(&h);
                BitR z = { h.out.b, h.out.n, 0, 0 };
                if (!hl || !read_header(d, &z, ll, dl) || z.pos != hl) CORRUPT(e);
            }
            if (w) { BitR z = { h.out.b, h.out.n, 0, 0 }; for (size_t k = 0; k < hl; k++) bw_put(w, br_get(&z, 1), 1); }
            sch_free(e, h.out.b);
        } else fixed_lens(ll, dl);
        if (w) {
            u16 lc[288], dc[32];
            huff_codes(lc, ll, 288);
            huff_codes(dc, dl, 32);
            size_t p = i;
            for (u32 k = 0; k < nt; k++) p -= d->tok[k] ? d->tok[k] >> 16 : 1;
            for (u32 k = 0; k < nt; k++) {
                const u32 t = d->tok[k];
                if (!t) { bw_put(w, lc[raw[p]], ll[raw[p]]); p++; continue; }
                const int s = len_sym(t >> 16), ds = dist_sym(t & 65535);
                bw_put(w, lc[257 + s], ll[257 + s]);
                bw_put(w, (t >> 16) - LBASE[s], LEXT[s]);
                bw_put(w, dc[ds], dl[ds]);
                bw_put(w, (t & 65535) - DBASE[ds], DEXT[ds]);
                p += t >> 16;
            }
            bw_put(w, lc[256], ll[256]);
        }
    }
    if (w) bw_align(w);
    pred_end(d);
}
