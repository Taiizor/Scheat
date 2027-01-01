/* Finds uncompressed pictures and sound, so that the right predictor is used.
 * Wrong guesses only cost compression, never correctness.
 * Copyright (c) 2026 Taiizor. MIT License. */
#include "layers.h"
#include "rls.h"
#include "sampled.h"

void hint_add(Env *e, Hints *h, size_t a, size_t end, int kind, u32 par) {
    if (h->n == h->cap) h->h = sch_grow(e, h->h, (h->cap = h->cap * 2 + 16) * sizeof *h->h);
    Hint *x = &h->h[h->n++];
    x->a = a;
    x->end = end;
    x->kind = (u8)kind;
    x->par = par;
}
void hint_pixels(Env *e, Hints *h, size_t a, size_t end, size_t row, size_t bpp) {
    if (row < 32 || row > PIX_ROW_MAX || end < a + 2 * row) return;
    const int cls = bpp == 1 ? 1 : bpp == 3 ? 2 : bpp == 4 ? 3 : 0;
    hint_add(e, h, a, end, cls ? SEG_PIX8 : SEG_GEN, PIX_PAR(row, cls));
}
void hints_remap(Hints *h, const Edit *ed, size_t n) {
    size_t k = 0, out = 0;
    i64 shift = 0;
    for (size_t i = 0; i < h->n; i++) {
        Hint x = h->h[i];
        while (k < n && ed[k].at + ed[k].del <= x.a) { shift += (i64)ed[k].ins - (i64)ed[k].del; k++; }
        if (k < n && ed[k].at < x.end) {
            if (x.par < PAR_CODE) continue;                 /* touched: forget it */
            x.a = (size_t)((i64)(ed[k].at < x.a ? ed[k].at + ed[k].ins : x.a) + shift); /* but code stays code */
            for (; k < n && ed[k].at + ed[k].del <= x.end; k++) shift += (i64)ed[k].ins - (i64)ed[k].del;
            x.end = (size_t)((i64)(k < n && ed[k].at < x.end ? ed[k].at : x.end) + shift);
        } else {
            x.a = (size_t)((i64)x.a + shift);
            x.end = (size_t)((i64)x.end + shift);
        }
        h->h[out++] = x;
    }
    h->n = out;
}
void hints_sort(Hints *h) { /* nearly sorted already: insertion sort, then drop overlaps */
    for (size_t i = 1; i < h->n; i++) {
        const Hint x = h->h[i];
        size_t k = i;
        for (; k && h->h[k - 1].a > x.a; k--) h->h[k] = h->h[k - 1];
        h->h[k] = x;
    }
    size_t out = 0;
    for (size_t i = 0; i < h->n; i++) if (!out || h->h[i].a >= h->h[out - 1].end) h->h[out++] = h->h[i];
    h->n = out;
}
const Hint *hint_at(const Hints *h, size_t a, size_t end) {
    size_t lo = 0, hi = h->n;
    while (lo < hi) { const size_t m = (lo + hi) / 2; if (h->h[m].end <= a) lo = m + 1; else hi = m; }
    for (; lo < h->n && h->h[lo].a < end; lo++) {
        const size_t x = h->h[lo].a > a ? h->h[lo].a : a, y = min_sz(h->h[lo].end, end);
        if ((y - x) * 10 >= (end - a) * 8) return &h->h[lo];
    }
    return NULL;
}

static size_t bmp(Env *e, const u8 *b, size_t n, size_t i, Hints *h) {
    if (i + 54 > n || le32(b + i + 6)) return 0;
    const u32 off = le32(b + i + 10), hs = le32(b + i + 14), w = le32(b + i + 18), bits = le16(b + i + 28), cmp = le32(b + i + 30);
    u32 ht = le32(b + i + 22);
    if (ht >> 31) ht = 0u - ht;                             /* top-down rows */
    if (hs < 40 || hs > 124 || le16(b + i + 26) != 1 || (bits != 8 && bits != 24 && bits != 32) || (cmp && cmp != 3)) return 0;
    if (!w || w > 16384 || !ht || ht > 65535 || off < hs) return 0;
    const size_t row = ((size_t)w * bits + 31) / 32 * 4;
    if ((u64)off + (u64)row * ht > n - i) return 0;
    hint_pixels(e, h, i + off, i + off + row * ht, row, bits / 8);
    return off + row * ht;
}
static size_t pnm(Env *e, const u8 *b, size_t n, size_t i, Hints *h) { /* P5: grey, P6: RGB */
    const size_t bpp = b[i + 1] == '6' ? 3 : 1;
    size_t p = i + 2, v[3];
    for (int k = 0; k < 3; k++) {
        while (p < n && (b[p] == ' ' || b[p] == '\n' || b[p] == '\t' || b[p] == '\r')) p++;
        if (p < n && b[p] == '#') { /* comment */
            while (p < n && b[p] != '\n') if (++p - i > 200) return 0;
            k--;
            continue;
        }
        const size_t start = p;
        for (v[k] = 0; p < n && b[p] >= '0' && b[p] <= '9' && v[k] < 100000; p++) v[k] = v[k] * 10 + b[p] - '0';
        if (p == start || p - i > 200) return 0;
    }
    p++;
    if (v[2] != 255 || !v[0] || !v[1] || p > n || (u64)v[0] * v[1] * bpp > n - p) return 0;
    hint_pixels(e, h, p, p + v[0] * v[1] * bpp, v[0] * bpp, bpp);
    return p - i + v[0] * v[1] * bpp;
}
static size_t wav(Env *e, const u8 *b, size_t n, size_t i, Hints *h) {
    if (i + 44 > n || memcmp(b + i + 8, "WAVEfmt ", 8)) return 0;
    const u32 fl = le32(b + i + 16), tag = le16(b + i + 20), ch = le16(b + i + 22), bits = le16(b + i + 34);
    if (fl < 16 || fl > 64 || (tag != 1 && tag != 0xfffe) || ch < 1 || ch > 2 || (bits != 16 && bits != 24)) return 0;
    size_t p = i + 20 + fl;
    for (int k = 0; k < 64 && p + 8 <= n; k++) {
        const size_t l = le32(b + p + 4);
        if (!memcmp(b + p, "data", 4)) {
            const size_t a = p + 8, end = l > n - a ? n : a + l; /* streams with an unknown length say 0xffffffff */
            if (end - a > 4096) hint_add(e, h, a, end, ch == 2 ? SEG_STEREO : SEG_MONO, bits == 24 ? SIG_24 : 0);
            return end - i;
        }
        if (l > n - p - 8) return 0;
        p += 8 + l + (l & 1);
    }
    return 0;
}
static size_t tiff(Env *e, const u8 *b, size_t n, size_t i, Hints *h, size_t *work) { /* work: strips we may still visit */
    const u8 *t = b + i;
    const size_t m = n - i;
    const int be = t[0] == 'M';
#define U16(o) (be ? be16(t + (o)) : le16(t + (o)))
#define U32(o) (be ? be32(t + (o)) : le32(t + (o)))
    const size_t ifd = U32(4);
    if (ifd < 8 || ifd + 2 > m) return 0;
    const u32 cnt = U16(ifd);
    if (cnt < 8 || cnt > 200 || ifd + 2 + 12 * (size_t)cnt > m) return 0;
    u32 w = 0, ht = 0, bits = 1, comp = 1, spp = 1, planar = 1, ns = 0, sizes = 0;
    size_t so = 0, sc = 0;
    for (u32 k = 0; k < cnt; k++) {
        const size_t o = ifd + 2 + 12 * (size_t)k;
        const u32 tag = U16(o), type = U16(o + 2), c = U32(o + 4), v = type == 3 ? U16(o + 8) : U32(o + 8);
        const size_t at = (type == 3 ? 2 : 4) * (u64)c <= 4 ? o + 8 : (size_t)U32(o + 8);
        if (tag == 256) w = v;
        else if (tag == 257) ht = v;
        else if (tag == 258) bits = c > 2 ? (at + 2 <= m ? U16(at) : 0) : U16(o + 8);
        else if (tag == 259) comp = v;
        else if (tag == 273 && type == 4) { so = at; ns = c; }
        else if (tag == 277) spp = v;
        else if (tag == 279) { sc = at; sizes = c | (type == 3 ? 1u << 31 : 0); }
        else if (tag == 284) planar = v;
    }
    if (comp != 1 || planar != 1 || !w || !ht || w > 65535 || ht > 65535 || !ns || (sizes & 0x7fffffff) != ns || (bits != 8 && bits != 16)) return 0;
    const int is16 = sizes >> 31;
    if ((u64)so + 4 * (u64)ns > m || (u64)sc + (is16 ? 2 : 4) * (u64)ns > m) return 0;
    const size_t row = (size_t)w * spp * (bits / 8);
    if (ns > *work) return 0;
    *work -= ns;
    size_t a = U32(so), end = a;                            /* merge strips that follow each other */
    for (u32 k = 0; k < ns; k++) {
        const size_t o = U32(so + 4 * (size_t)k), l = is16 ? U16(sc + 2 * (size_t)k) : U32(sc + 4 * (size_t)k);
        if (o != end || l > m - min_sz(o, m)) return 0;
        end += l;
    }
    if (bits == 8) hint_pixels(e, h, i + a, i + end, row, spp);
    else if (spp == 1 && w >= 32 && w <= SIG_WMAX && end - a > 4096) hint_add(e, h, i + a, i + end, SEG_MONO, w | (be ? SIG_BE : 0) | SIG_PHASE((i + a) & 1));
    return a < 8 ? 0 : 4;
#undef U16
#undef U32
}

void media_scan(Env *e, const u8 *b, size_t n, Hints *h) {
    size_t work = n / 4 + 65536;
    for (size_t i = 0; i + 64 < n;) {
        size_t l = 0;
        if (b[i] == 'B' && b[i + 1] == 'M') l = bmp(e, b, n, i, h);
        else if (b[i] == 'R' && !memcmp(b + i, "RIFF", 4)) l = wav(e, b, n, i, h);
        else if (b[i] == 'P' && (b[i + 1] == '5' || b[i + 1] == '6') && (b[i + 2] == '\n' || b[i + 2] == ' ')) l = pnm(e, b, n, i, h);
        else if ((b[i] == 'I' && !memcmp(b + i, "II*\0", 4)) || (b[i] == 'M' && !memcmp(b + i, "MM\0*", 4))) l = tiff(e, b, n, i, h, &work);
        i += l ? l : 1;
    }
}
