/* The recompression layer: finds compressed streams inside the data (ZIP, PDF,
 * PNG, gzip, JPEG, GIF, base64 ...), replaces them by their uncompressed
 * content, and records how to rebuild every one of them bit for bit.
 * Copyright (c) 2026 Taiizor. MIT License. */
#include "layers.h"
#include "deflate.h"
#include "gif.h"
#include "jpeg.h"
#include "rls.h"

enum { K_DEFLATE, K_ZLIB, K_PNG, K_JPEG, K_GIF, K_BASE64, K_COUNT };
#define MIN_RAW 32u
#define BATCH (2u << 20)            /* streams are processed in parallel batches of this much work */

typedef struct {
    size_t org, orglen;             /* place in the original data */
    size_t n;                       /* size of the replacement in the output */
    size_t comp;                    /* deflate: size of the bare stream */
    u64 scratch;                    /* extra memory needed to rebuild it */
    u8 *raw;                        /* the replacement (compressing) or the rebuilt bytes (decompressing) */
    size_t off;                     /* decompressing: place of the replacement in t */
    u32 a, row, bpp;                /* a: IDAT size, JPEG size, base64 line length */
    u32 hrow, hbpp;                 /* compressing only: pixels without PNG filters */
    u8 kind, wbits, preset, cmf, flg, p; /* p: JPEG fill bit, GIF code size, base64 line ending */
    u8 ok, newbatch;
} Stream;
typedef struct { Stream *s; size_t n, cap; } Streams;
typedef struct { size_t i0, i1; Rc c; int err; u8 *in; size_t in_n; } Batch;
typedef struct {
    const u8 *b;                    /* encoder: the input; decoder: the layer's data */
    size_t n;
    Stream *s;
    Batch *bat;
    u64 max_scratch;
    /* decoder */
    u8 *dst;                        /* one thread: rebuild in place, no extra memory. Several: NULL */
    size_t org, at, done;           /* output size, position in b (dst only), bytes rebuilt so far */
} Job;

/* ---------- PNG ---------- */
static int paeth(int a, int b, int c) {
    const int p = a + b - c, x = abs(p - a), y = abs(p - b), z = abs(p - c);
    return x <= y && x <= z ? a : y <= z ? b : c;
}
static int png_pred(int f, const u8 *px, size_t k, size_t x, size_t row, size_t bpp) {
    const int a = x >= bpp ? px[k - bpp] : 0, b = k >= row ? px[k - row] : 0, c = x >= bpp && k >= row ? px[k - row - bpp] : 0;
    return f == 1 ? a : f == 2 ? b : f == 3 ? (a + b) / 2 : f == 4 ? paeth(a, b, c) : 0;
}
/* scanlines (filter type + filtered bytes) -> all filter types, then plain pixels */
static u8 *png_unfilter(Env *e, const u8 *raw, size_t n, size_t row, size_t bpp) {
    const size_t h = n / (row + 1);
    for (size_t y = 0; y < h; y++) if (raw[y * (row + 1)] > 4) return NULL;
    u8 *o = sch_alloc_raw(e, n + 1);
    for (size_t y = 0, k = 0; y < h; y++) {
        const int f = o[y] = raw[y * (row + 1)];
        for (size_t x = 0; x < row; x++, k++) o[h + k] = (u8)(raw[y * (row + 1) + 1 + x] + png_pred(f, o + h, k, x, row, bpp));
    }
    return o;
}
static u8 *png_refilter(Env *e, const u8 *t, size_t n, size_t row, size_t bpp) {
    const size_t h = n / (row + 1);
    u8 *o = sch_alloc_raw(e, n + 1);
    for (size_t y = 0, k = 0; y < h; y++) {
        const int f = t[y];
        o[y * (row + 1)] = (u8)f;
        for (size_t x = 0; x < row; x++, k++) o[y * (row + 1) + 1 + x] = (u8)(t[h + k] - png_pred(f, t + h, k, x, row, bpp));
    }
    return o;
}
/* Join consecutive IDAT chunks. They must be equally long, except for the last one. */
static u8 *png_gather(Env *e, const u8 *b, size_t n, size_t p, size_t *zn, size_t *end, u32 *chunk, size_t *seen) { /* seen: bytes looked at */
    const u32 first = be32(b + p);
    u32 last = first;
    size_t q = p, k = 0;
    while (q + 12 <= n && !memcmp(b + q + 4, "IDAT", 4)) {
        const u32 l = be32(b + q);
        *seen = q - p + 12;
        if (l > n - q - 12 || !l || (q > p && last != first) || l > first) return NULL;
        *seen += l;
        if (sch_crc32(b + q + 4, (size_t)l + 4) != be32(b + q + 8 + l)) return NULL;
        last = l;
        k += l;
        q += 12 + (size_t)l;
    }
    if (!k) return NULL;
    u8 *z = sch_alloc_raw(e, k + 1);
    *zn = 0;
    for (size_t a = p; a < q;) { const u32 l = be32(b + a); memcpy(z + *zn, b + a + 8, l); *zn += l; a += 12 + (size_t)l; }
    *end = q;
    *chunk = first;
    return z;
}

/* ---------- PDF ---------- */
static u32 pdf_num(const u8 *b, size_t from, size_t to, const char *key) {
    const size_t kl = strlen(key);
    for (size_t i = from; i + kl < to; i++)
        if (!memcmp(b + i, key, kl)) {
            u32 v = 0;
            i += kl;
            while (i < to && b[i] == ' ') i++;
            while (i < to && b[i] >= '0' && b[i] <= '9' && v < 100000) v = v * 10 + b[i++] - '0';
            return v;
        }
    return 0;
}
/* An image XObject tells its size in the dictionary in front of the stream */
static void pdf_image(const u8 *b, size_t at, Stream *s) {
    size_t from = at > 1500 ? at - 1500 : 0;
    for (size_t i = at; i > from + 3; i--) if (!memcmp(b + i - 3, "obj", 3)) { from = i; break; }
    const size_t w = pdf_num(b, from, at, "/Width"), h = pdf_num(b, from, at, "/Height");
    if (!w || !h) return;
    for (size_t p = 1; p <= 4; p++) {
        if (p == 2) continue;
        if (w * p * h == s->n) { s->hrow = (u32)(w * p); s->hbpp = (u32)p; return; }
        if ((w * p + 1) * h == s->n) { s->row = (u32)(w * p); s->bpp = (u32)p; return; }
    }
}

/* ---------- base64 ---------- */
static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static int b64val(unsigned c) {
    return c >= 'A' && c <= 'Z' ? (int)c - 'A' : c >= 'a' && c <= 'z' ? (int)c - 'a' + 26 : c >= '0' && c <= '9' ? (int)c - '0' + 52 : c == '+' ? 62 : c == '/' ? 63 : -1;
}
static size_t b64_len(size_t n, size_t line, int crlf) { /* encoded size of n bytes */
    const size_t c = (n + 2) / 3 * 4;
    return c + (line && c ? (c - 1) / line * (crlf ? 2 : 1) : 0);
}
static void b64_encode(const u8 *s, size_t n, size_t line, int crlf, u8 *o) {
    size_t col = 0;
    for (size_t i = 0; i < n; i += 3) {
        const u32 v = (u32)s[i] << 16 | (i + 1 < n ? (u32)s[i + 1] << 8 : 0) | (i + 2 < n ? s[i + 2] : 0);
        for (int k = 0; k < 4; k++) {
            if (line && col == line) { if (crlf) *o++ = '\r'; *o++ = '\n'; col = 0; }
            *o++ = i + (size_t)k > n && k > 1 ? '=' : (u8)B64[v >> (18 - 6 * k) & 63];
            col++;
        }
    }
}
/* Text at b[i] that is certainly base64: long, varied, regular lines. Decoded into *out.
 * seen: characters looked at */
static size_t b64_find(Env *e, const u8 *b, size_t n, size_t i, Stream *s, u8 **out, size_t *seen_n) {
    size_t p = i;
    u32 seen[8] = { 0 };
    int kinds = 0;
    while (p < n && b64val(b[p]) >= 0) p++;
    size_t line = p - i;
    int crlf = 0;
    *seen_n = line;
    if (line < 60) return 0;
    for (size_t k = i; k < min_sz(p, i + 512); k++) { const u32 m = 1u << (b[k] & 31); kinds += !(seen[b[k] >> 5] & m); seen[b[k] >> 5] |= m; }
    if (line >= 256 || (p < n && b[p] == '=')) { if (line < 256) return 0; line = 0; }
    else {
        if (line > 128 || line % 4) return 0;
        crlf = p + 1 < n && b[p] == '\r' && b[p + 1] == '\n';
        if (!crlf && !(p < n && b[p] == '\n')) return 0;
        while (p < n) { /* further lines */
            const size_t q = p + (crlf ? 2 : 1);
            if (p >= i + 1024 && kinds < 40) return 0; /* `kinds` is final: lists of hashes and the like */
            if (crlf ? !(p + 1 < n && b[p] == '\r' && b[p + 1] == '\n') : b[p] != '\n') break;
            size_t r = q;
            while (r < n && r < q + line && b64val(b[r]) >= 0) r++;
            if (r == q) break;
            for (size_t k = q; k < r && p < i + 1024; k++) { const u32 m = 1u << (b[k] & 31); kinds += !(seen[b[k] >> 5] & m); seen[b[k] >> 5] |= m; }
            p = r;
            *seen_n = p - i;
            if (r < q + line) break;
        }
    }
    if (kinds < 40) return 0;
    /* padding, then whole groups of four only */
    size_t end = p;
    while (end < n && b[end] == '=' && end < p + 2) end++;
    size_t chars = 0;
    for (size_t k = i; k < end; k++) chars += b[k] != '\r' && b[k] != '\n';
    if (chars % 4 || chars < 256) return 0;
    u8 *o = sch_alloc_raw(e, chars / 4 * 3 + 1), *w = o;
    u32 acc = 0;
    int cnt = 0;
    for (size_t k = i; k < p; k++) {
        const int v = b64val(b[k]);
        if (v < 0) continue;
        acc = acc << 6 | (u32)v;
        if (++cnt == 4) { *w++ = (u8)(acc >> 16); *w++ = (u8)(acc >> 8); *w++ = (u8)acc; cnt = 0; acc = 0; }
    }
    if (cnt == 2) *w++ = (u8)(acc >> 4);
    else if (cnt == 3) { *w++ = (u8)(acc >> 10); *w++ = (u8)(acc >> 2); }
    s->n = (size_t)(w - o);
    s->a = (u32)line;
    s->p = (u8)crlf;
    s->org = i;
    s->orglen = end - i;
    if (cnt == 1 || b64_len(s->n, line, crlf) != s->orglen) { sch_free(e, o); return 0; }
    u8 *t = sch_alloc_raw(e, s->orglen);
    b64_encode(o, s->n, line, crlf, t);
    const int same = !memcmp(t, b + i, s->orglen);
    sch_free(e, t);
    if (!same) { sch_free(e, o); return 0; }
    *out = o;
    return s->orglen;
}

/* ---------- finding streams ---------- */
static int zlib_header_at(const u8 *h) { return (h[0] & 15) == 8 && h[0] >> 4 < 8 && !((h[0] << 8 | h[1]) % 31) && !(h[1] & 32); }

/* Failed attempts are normal, but crafted data must not make them quadratic: after
 * a budget proportional to the input is used up, only the streams found so far count. */
static void scan(Env *e, const u8 *b, size_t n, const Ranges *where, size_t max_out, Streams *st) {
    const Range all = { 0, n }, *part = where->r ? where->r : &all, *stop = part + (where->r ? where->n : 1);
    Df *d = df_new(e);
    DfParsed P;
    memset(&P, 0, sizeof P);
    size_t total = 0, ihdr = 0, gif_w = 0, b64_from = 0;
    i64 budget = (i64)n * 8 + (64 << 20);
    int gif_lace = 0;
    /* most bytes cannot start anything. 1: may start a stream, 2: a base64 character */
    u8 first[256];
    for (int k = 0; k < 256; k++) first[k] = (u8)(((k & 15) == 8 && k < 128) || strchr("\x89GP\x1f\xff,", k ? k : 1) != NULL) | (u8)((b64val((u8)k) >= 0) << 1);
    for (size_t i = part->a; i + 8 < n && total < max_out && budget > 0;) {
        while (i >= part->end) {
            if (++part == stop) goto done;
            if (i < part->a) i = part->a;
        }
        if (i + 8 >= n) break;
        if (!(first[b[i]] & 1) && b[i + 4] != 'I' && (!(first[b[i]] & 2) || i < b64_from || (i && first[b[i - 1]] & 2))) { i++; continue; }
        Stream s;
        memset(&s, 0, sizeof s);
        size_t q = 0;                       /* start of a deflate stream */
        const u8 *from = b;
        size_t fn = n;
        u8 *z = NULL;
        int found = 0;
        const u8 c0 = b[i], c1 = b[i + 1];
        s.wbits = 15;

        if (c0 == 0x89 && !memcmp(b + i, "\x89PNG\r\n\x1a\n", 8) && i + 33 < n) ihdr = i + 16;
        if (c0 == 'G' && !memcmp(b + i, "GIF8", 4)) gif_w = 1;
        if (c0 == 'P' && c1 == 'K' && b[i + 2] == 3 && b[i + 3] == 4 && i + 30 < n && b[i + 8] == 8) {
            q = i + 30 + le16(b + i + 26) + le16(b + i + 28);
            s.kind = K_DEFLATE;
        } else if (c0 == 0x1f && c1 == 0x8b && b[i + 2] == 8 && b[i + 3] < 32 && i + 18 < n) { /* gzip */
            const int f = b[i + 3];
            q = i + 10;
            if (f & 4) q += 2 + le16(b + q);
            for (int k = 8; k <= 16; k *= 2) if (f & k) { while (q < n && b[q]) q++; q++; }
            if (f & 2) q += 2;
            s.kind = K_DEFLATE;
        } else if (b[i + 4] == 'I' && !memcmp(b + i + 4, "IDAT", 4)) {
            size_t seen = 0;
            z = png_gather(e, b, n, i, &fn, &s.orglen, &s.a, &seen);
            if (!z) budget -= (i64)seen;
            else if (fn > 6 && zlib_header_at(z)) { from = z; q = 2; s.kind = K_PNG; }
        } else if (c0 == 0xff && c1 == 0xd8 && b[i + 2] == 0xff) {
            Buf head = { NULL, 0, 0, 0, e };
            size_t used = 0;
            Jpeg *j = jpeg_parse(e, b + i, n - i, &used, &head);
            if (j && used < 1u << 31) {
                s.kind = K_JPEG;
                s.scratch = jpeg_coef_bytes(j);
                s.org = i;
                s.orglen = used;
                s.a = (u32)used;
                s.p = (u8)jpeg_pad(j);
                s.raw = head.b;
                s.n = head.n;
                found = 1;
            } else { sch_free(e, head.b); budget -= (i64)used; }
            jpeg_free(e, j);
        } else if (gif_w && c0 == 0x2c && i + 11 < n) { /* GIF image descriptor */
            const size_t w = le16(b + i + 5), lct = b[i + 9] & 128 ? (size_t)3 << ((b[i + 9] & 7) + 1) : 0, at = i + 10 + lct;
            GifParsed g;
            memset(&g, 0, sizeof g);
            if (w && at < n && gif_parse(e, b + at, n - at, min_sz(max_out - total, (size_t)w * le16(b + i + 7) + 1), &g)) {
                s.kind = K_GIF;
                s.org = at;
                s.orglen = g.used;
                s.n = g.n;
                s.p = (u8)g.bits;
                gif_lace = b[i + 9] >> 6 & 1;
                if (!gif_lace) { s.hrow = (u32)w; s.hbpp = 1; }
                gif_parsed_free(e, &g);
                found = s.n >= MIN_RAW;
            }
            if (!found) budget -= (i64)g.used + 64;
        } else if (zlib_header_at(b + i)) {
            q = i + 2;
            s.kind = K_ZLIB;
        }
        if (!found && !q && i >= b64_from && b64val(c0) >= 0 && (!i || b64val(b[i - 1]) < 0)) {
            size_t k = i, seen = 0;
            while (k < n && k < i + 60 && b64val(b[k]) >= 0) k++;
            if (k == i + 60 && b64_find(e, b, n, i, &s, &s.raw, &seen)) { s.kind = K_BASE64; found = 1; }
            else if (seen) b64_from = i + seen; /* the following lines would fail in the same way */
            if (!found && !zlib_header_at(b + i)) { sch_free(e, z); i++; continue; }
        }
        const int tried = !found && q && q < fn;
        const int valid = tried && df_parse(d, &P, from + q, fn - q, max_out - total);
        if (valid && P.n >= MIN_RAW && P.used >= 24) {
            s.comp = P.used;
            s.n = P.n;
            found = 1;
            if (s.kind == K_DEFLATE) { s.org = q; s.orglen = P.used; }
            else {
                const u8 *h = from + q - 2;
                const int ad = q + P.used + 4 <= fn && be32(from + q + P.used) == sch_adler32(P.raw, P.n);
                s.wbits = (u8)((h[0] >> 4) + 8 < 9 ? 9 : (h[0] >> 4) + 8);
                s.cmf = h[0];
                s.flg = h[1];
                if (s.kind == K_PNG) {
                    found = ad && q + P.used + 4 == fn;
                    s.org = i;
                    s.orglen -= i;
                    if (ihdr && !b[ihdr + 12]) { /* not interlaced: undo the scanline filters */
                        static const u8 channels[7] = { 1, 0, 3, 1, 2, 0, 4 };
                        const u32 w = be32(b + ihdr), ht = be32(b + ihdr + 4), bits = b[ihdr + 8], ct = b[ihdr + 9];
                        if (ct < 7 && channels[ct] && w && ht && w < 1u << 24 && bits <= 16) {
                            const size_t row = ((size_t)w * bits * channels[ct] + 7) / 8;
                            if ((row + 1) * ht == P.n) { s.row = (u32)row; s.bpp = bits * channels[ct] < 8 ? 1 : bits * channels[ct] / 8; }
                        }
                    }
                } else if (ad) { s.org = q - 2; s.orglen = P.used + 6; pdf_image(b, i, &s); }
                else { s.kind = K_DEFLATE; s.wbits = 15; s.org = q; s.orglen = P.used; found = P.n >= 512; }
            }
        }
        sch_free(e, z);
        if (!found) { if (tried) budget -= (i64)P.n + 256; i++; continue; }
        if (st->n == st->cap) st->s = sch_grow(e, st->s, (st->cap = st->cap * 2 + 64) * sizeof *st->s);
        st->s[st->n++] = s;
        total += s.n;
        i = s.org + s.orglen;
    }
done:
    df_parsed_free(e, &P);
    sch_free(e, d);
}

/* ---------- batches ---------- */
static size_t work(const Stream *s) { return s->kind == K_JPEG ? s->orglen * 8 : s->n; }
static Batch *make_batches(Env *e, Stream *s, size_t n, int *count) {
    int k = 0;
    for (size_t i = 0; i < n; i++) k += !i || s[i].newbatch;
    Batch *b = sch_alloc(e, (size_t)(k + 1) * sizeof *b);
    k = 0;
    for (size_t i = 0; i < n; i++) {
        if (!i || s[i].newbatch) b[k++].i0 = i;
        b[k - 1].i1 = i + 1;
    }
    *count = k;
    return b;
}
static u8 *keep(Env *e, void *p) { return sch_detach(e, p); }

typedef struct { Rc *c; DfModel *m, *trial; GifModel *gm; Df *d; DfParsed P; int last; } EncodeState;

/* Take one stream apart and rebuild it. Only if that gives the original bytes is
 * it accepted (s->ok) and coded. Uses the child Env t: failing is not an error. */
static void encode_stream(Env *e, Env *t, EncodeState *x, const u8 *b, Stream *s) {
    const u8 *org = b + s->org;
    if (s->kind == K_JPEG) {
        Buf head = { NULL, 0, 0, 0, t }, out = { NULL, 0, 0, 0, t };
        size_t used;
        Jpeg *j = jpeg_parse(t, org, s->orglen, &used, &head);
        if (!j || used != s->orglen) return;
        jpeg_write(j, head.b, head.n, &out);
        if (out.n != s->orglen || memcmp(out.b, org, out.n)) return;
        jpeg_code(j, x->c);
        s->ok = 1;
        return;
    }
    Rc *dry = sch_alloc(t, sizeof *dry);
    rc_start_dry(dry);
    if (s->kind == K_GIF) {
        GifParsed g;
        Buf out = { NULL, 0, 0, 0, t };
        if (!gif_parse(t, org, s->orglen, s->n, &g)) return;
        gif_code(t, gif_model_new(t), dry, g.px, g.n, g.bits, &g, &out);
        if (out.n != s->orglen || memcmp(out.b, org, out.n)) return;
        gif_code(t, x->gm, x->c, g.px, g.n, g.bits, &g, NULL);
        s->raw = keep(t, g.px);
        s->ok = 1;
        return;
    }
    size_t zn, end, seen;
    u32 ch;
    DfParsed *P = &x->P;
    if (!x->d) x->d = df_new(e);
    const u8 *z = s->kind == K_PNG ? png_gather(t, b, s->org + s->orglen, s->org, &zn, &end, &ch, &seen) : NULL;
    const u8 *src = z ? z + 2 : org + (s->kind == K_ZLIB ? 2 : 0);
    if (!df_parse(x->d, P, src, s->comp, s->n)) return;
    s->preset = (u8)df_guess(x->d, P, s->wbits, x->last);
    BitW w = { { NULL, 0, 0, 0, t }, 0, 0 };
    df_model_copy(x->trial, x->m);
    df_code(x->d, x->trial, dry, P->raw, P->n, s->preset, s->wbits, P, src, &w);
    if (w.out.n != s->comp || memcmp(w.out.b, src, s->comp)) return;
    if ((dry->cost >> 19) >= (u64)s->comp * 12 / 100 + 4) return;   /* exact, but too expensive to be worth it */
    x->last = s->preset;
    df_code(x->d, x->m, x->c, P->raw, P->n, s->preset, s->wbits, P, src, NULL);
    u8 *u = s->row ? png_unfilter(e, P->raw, P->n, s->row, s->bpp) : NULL;
    if (!u) {
        s->row = s->bpp = 0;
        u = P->raw;
        P->raw = NULL;
        P->rcap = 0;
    }
    s->raw = keep(e, u);
    s->ok = 1;
}
static void try_stream(Env *e, EncodeState *x, const u8 *b, Stream *s) {
    Env *t = sch_env_child(e);
    if (!setjmp(t->jb)) encode_stream(e, t, x, b, s);
    const int err = t->err;
    sch_env_child_free(e);
    if (err == SCHEAT_ERROR_MEMORY) sch_fail(e, err);
}
static void encode_batch(void *ctx, int k) {
    const Job *J = ctx;
    Batch *B = &J->bat[k];
    Env env, *e = &env;
    sch_env_init(e);
    if (setjmp(e->jb)) { B->err = e->err; sch_env_free(e); return; }
    EncodeState *x = sch_alloc(e, sizeof *x);
    x->c = sch_alloc(e, sizeof *x->c);
    rc_start_enc(x->c, e);
    x->m = df_model_new(e);
    x->trial = df_model_new(e);
    x->gm = gif_model_new(e);
    for (size_t i = B->i0; i < B->i1; i++) {
        if (J->s[i].kind == K_BASE64) J->s[i].ok = 1;       /* checked when it was found */
        else try_stream(e, x, J->b, &J->s[i]);
    }
    rc_finish(x->c);
    B->c = *x->c;
    keep(e, x->c->out.b);
    sch_env_free(e);
}

/* The unchanged data in front of stream i */
static void copy_gap(Env *e, Job *J, u8 *dst, size_t to) {
    const size_t gap = to - J->at;
    if (gap > J->org - J->done) CORRUPT(e);
    memcpy(dst + J->done, J->b + J->at, gap);
    J->done += gap;
    J->at = to;
}
static void decode_batch(void *ctx, int k) {
    Job *J = ctx;
    Batch *B = &J->bat[k];
    Env env, *e = &env;
    sch_env_init(e);
    if (setjmp(e->jb)) { B->err = e->err; sch_env_free(e); return; }
    Rc *c = sch_alloc(e, sizeof *c);
    rc_start_dec(c, e, B->in, B->in_n);
    DfModel *m = df_model_new(e);
    GifModel *gm = gif_model_new(e);
    Df *d = NULL;
    for (size_t i = B->i0; i < B->i1; i++) {
        Stream *s = &J->s[i];
        const u8 *t = J->b + s->off;
        /* `max` keeps damaged data from using much more memory than the header promised */
        Buf out = { NULL, 0, 0, 0, e };
        if (J->dst) {
            copy_gap(e, J, J->dst, s->off);
            out.b = J->dst + J->done;
            out.cap = J->org - J->done;
        }
        const size_t done = J->dst ? J->done : sch_add(&J->done, 0);
        if (done >= J->org || (s->row && s->n > J->max_scratch)) CORRUPT(e);
        out.max = J->org - done;
        if (s->kind == K_BASE64) {
            const size_t l = b64_len(s->n, s->a, s->p);
            buf_need(&out, l);
            out.n = l;
            b64_encode(t, s->n, s->a, s->p, out.b);
        } else if (s->kind == K_JPEG) {
            Jpeg *j = jpeg_from_header(e, t, s->n, s->a, s->p, J->max_scratch);
            jpeg_code(j, c);
            jpeg_write(j, t, s->n, &out);
            jpeg_free(e, j);
        } else if (s->kind == K_GIF) gif_code(e, gm, c, t, s->n, s->p, NULL, &out);
        else {
            BitW w = { out, 0, 0 };
            if (!d) d = df_new(e);
            u8 *f = s->row ? png_refilter(e, t, s->n, s->row, s->bpp) : NULL;
            if (s->kind != K_DEFLATE) { bw_put(&w, s->cmf, 8); bw_put(&w, s->flg, 8); }
            df_code(d, m, c, f ? f : t, s->n, s->preset, s->wbits, NULL, NULL, &w);
            if (s->kind != K_DEFLATE) {
                u8 a[4];
                wr_be32(a, sch_adler32(f ? f : t, s->n));
                buf_put(&w.out, a, 4);
            }
            sch_free(e, f);
            out = w.out;
            if (s->kind == K_PNG) { /* split into IDAT chunks again */
                buf_spread(&out, 0, s->a, 8, 4);
                for (size_t a = 0; a < out.n;) {
                    const size_t l = min_sz(out.n - a - 12, s->a);
                    wr_be32(out.b + a, (u32)l);
                    memcpy(out.b + a + 4, "IDAT", 4);
                    wr_be32(out.b + a + 8 + l, sch_crc32(out.b + a + 4, l + 4));
                    a += l + 12;
                }
            }
        }
        s->orglen = out.n;
        if (J->dst) { J->done += out.n; J->at += s->n; continue; }
        s->raw = keep(e, out.cap - out.n > out.n / 8 ? sch_grow(e, out.b, out.n) : out.b);
        if (sch_add(&J->done, out.n) > J->org) CORRUPT(e);
    }
    sch_env_free(e);
}

/* ---------- the plan: where the streams are and how to treat them ---------- */
typedef struct { NumModel gap, size, chunk, row, bpp, line; Prob kind[8], wbits[8], preset[64], hdr[2][256], p[16], batch; } PlanModel;

static void code_plan(Env *e, Rc *c, Streams *st) {
    PlanModel *m = sch_alloc(e, sizeof *m);
    prob_init((Prob *)(void *)m, sizeof *m / sizeof(Prob));
    const int dec = c->mode == RC_DEC;
    const size_t n = rc_num(c, &m->size, (u32)st->n);
    if (dec) {
        st->s = NULL;
        st->n = st->cap = 0;
    }
    size_t prev = 0;
    for (size_t i = 0; i < n; i++) {
        if (dec) { /* grow step by step: a damaged count must not allocate gigabytes */
            if (st->n == st->cap) {
                st->s = sch_grow(e, st->s, (st->cap = st->cap * 2 + 64) * sizeof *st->s);
                memset(st->s + st->n, 0, (st->cap - st->n) * sizeof *st->s);
            }
            st->n++;
        }
        Stream *s = &st->s[i];
        const size_t gap = rc_num(c, &m->gap, (u32)(s->org - prev));
        if (dec) s->org = gap;                  /* for now: distance from the previous stream */
        s->kind = (u8)rc_tree(c, m->kind, 3, s->kind);
        if (s->kind >= K_COUNT) CORRUPT(e);
        s->n = rc_num(c, &m->size, (u32)s->n);
        s->newbatch = (u8)rc_prob(c, &m->batch, s->newbatch);
        if (s->kind <= K_PNG) {
            s->preset = (u8)rc_tree(c, m->preset, 6, s->preset);
            if (!df_preset_ok(s->preset)) CORRUPT(e);
            if (dec) s->wbits = 15;                 /* bare deflate streams always use the full window */
            if (s->kind != K_DEFLATE) {
                s->wbits = (u8)(8 + rc_tree(c, m->wbits, 3, dec ? 0 : (s->cmf >> 4 < 1 ? 1 : s->cmf >> 4)));
                s->cmf = (u8)rc_tree(c, m->hdr[0], 8, s->cmf);
                s->flg = (u8)rc_tree(c, m->hdr[1], 8, s->flg);
                s->row = rc_num(c, &m->row, s->row);
                if (s->row) s->bpp = rc_num(c, &m->bpp, s->bpp);
                if (s->wbits < 9 || (s->row && (s->n % ((size_t)s->row + 1) || !s->bpp || s->bpp > 8))) CORRUPT(e);
            }
            if (s->kind == K_PNG) { s->a = rc_num(c, &m->chunk, s->a); if (!s->a) CORRUPT(e); }
        } else {
            s->p = (u8)rc_tree(c, m->p, 4, s->p);
            if (s->kind == K_JPEG) s->a = rc_num(c, &m->chunk, s->a);
            if (s->kind == K_BASE64) { s->a = rc_num(c, &m->line, s->a); if (s->a > 128) CORRUPT(e); }
            if (s->kind == K_GIF && (s->p < 2 || s->p > 8)) CORRUPT(e);
        }
        if (!dec) prev = s->org + s->orglen;
    }
    sch_free(e, m);
}

/* The last line of defence: undo the whole layer and compare. Whatever goes wrong
 * in here, the caller's data must survive. */
static int layer_is_exact(Env *e, int threads, const u8 *b, size_t n, const Buf *out, const Buf *side, u64 max_scratch) {
    Env *t = sch_env_child(e);
    volatile int same = 0;
    if (!setjmp(t->jb)) {
        u8 *o = sch_alloc_raw(t, n + 1);
        recompress_inverse(t, threads, out->b, out->n, side->b, side->n, o, n, max_scratch);
        same = !memcmp(o, b, n);
    }
    const int err = t->err;
    sch_env_child_free(e);
    if (err == SCHEAT_ERROR_MEMORY) sch_fail(e, err);
    return same;
}

int recompress_forward(Env *e, int threads, const u8 *b, size_t n, size_t max_out, Buf *out, Buf *side, Hints *h, Ranges *fresh, u64 *max_scratch) {
    Streams st = { NULL, 0, 0 };
    scan(e, b, n, fresh, max_out, &st);
    if (!st.n) return 0;
    size_t sum = 0;
    for (size_t i = 0; i < st.n; i++) {
        if (sum >= BATCH) { st.s[i].newbatch = 1; sum = 0; }
        sum += work(&st.s[i]);
    }
    int nb = 0;
    Job J = { b, n, st.s, make_batches(e, st.s, st.n, &nb), 0, NULL, 0, 0, 0 };
    sch_parallel(threads, nb, encode_batch, &J);
    int err = 0;
    for (int k = 0; k < nb; k++) { if (J.bat[k].err && !err) err = J.bat[k].err; sch_adopt(e, J.bat[k].err ? NULL : J.bat[k].c.out.b); }
    for (size_t i = 0; i < st.n; i++) if (st.s[i].kind != K_JPEG && st.s[i].kind != K_BASE64) sch_adopt(e, st.s[i].raw);
    if (err) sch_fail(e, err);
    /* drop the streams that did not work out */
    size_t k = 0;
    int kb = 0;
    for (int j = 0; j < nb; j++) {
        const size_t before = k;
        for (size_t i = J.bat[j].i0; i < J.bat[j].i1; i++) {
            if (!st.s[i].ok) { sch_free(e, st.s[i].raw); continue; }
            Stream s = st.s[i];
            s.newbatch = k && k == before;
            if (s.row) s.scratch = s.n;             /* for the filtered rows */
            if (s.scratch > *max_scratch) *max_scratch = s.scratch;
            st.s[k++] = s;
        }
        if (k > before) J.bat[kb++] = J.bat[j];
    }
    st.n = k;
    nb = kb;
    if (!k) { sch_free(e, st.s); sch_free(e, J.bat); return 0; }

    Edit *ed = sch_alloc_raw(e, k * sizeof *ed);
    size_t at = 0;
    for (size_t i = 0; i < k; i++) ed[i] = (Edit){ st.s[i].org, st.s[i].orglen, st.s[i].n };
    hints_remap(h, ed, k);
    sch_free(e, fresh->r);
    fresh->r = sch_alloc_raw(e, k * sizeof *fresh->r);
    fresh->n = k;
    for (size_t i = 0; i < k; i++) {
        const Stream *s = &st.s[i];
        buf_put(out, b + at, s->org - at);
        const size_t o = out->n;
        buf_put(out, s->raw, s->n);
        fresh->r[i] = (Range){ o, out->n };
        at = s->org + s->orglen;
        if (s->row) hint_pixels(e, h, o + s->n / ((size_t)s->row + 1), out->n, s->row, s->bpp);
        else if (s->hrow) hint_pixels(e, h, o, out->n, s->hrow, s->hbpp);
        sch_free(e, s->raw);
    }
    buf_put(out, b + at, n - at);
    hints_sort(h);
    sch_free(e, ed);

    Rc *c = sch_alloc(e, sizeof *c);
    rc_start_enc(c, e);
    code_plan(e, c, &st);
    rc_finish(c);
    buf_varint(side, c->out.n);
    buf_varint(side, (u64)nb);
    for (int i = 0; i < nb; i++) buf_varint(side, J.bat[i].c.out.n);
    buf_put(side, c->out.b, c->out.n);
    for (int i = 0; i < nb; i++) { buf_put(side, J.bat[i].c.out.b, J.bat[i].c.out.n); sch_free(e, J.bat[i].c.out.b); }
    sch_free(e, c->out.b);
    sch_free(e, c);
    sch_free(e, J.bat);
    sch_free(e, st.s);
    if (!layer_is_exact(e, threads, b, n, out, side, *max_scratch)) {
#if defined(FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION)
        abort(); /* data would be safe, but it is a bug: let the fuzzer report it */
#endif
        sch_free(e, out->b);
        sch_free(e, side->b);
        memset(out, 0, sizeof *out);
        memset(side, 0, sizeof *side);
        h->n = 0;
        return 0;
    }
    return 1;
}

void recompress_inverse(Env *e, int threads, const u8 *t, size_t n, const u8 *side, size_t sn, u8 *out, size_t org, u64 max_scratch) {
    Rd r = { side, sn, 0, e };
    Streams st = { NULL, 0, 0 };
    const u64 pl = rd_varint(&r), nb = rd_varint(&r);
    if (nb > sn || pl > sn) CORRUPT(e);
    u64 *len = sch_alloc_raw(e, (size_t)(nb + 1) * sizeof *len);
    for (u64 i = 0; i < nb; i++) len[i] = rd_varint(&r);
    Rc *c = sch_alloc(e, sizeof *c);
    rc_start_dec(c, e, rd_bytes(&r, (size_t)pl), (size_t)pl);
    code_plan(e, c, &st);
    sch_free(e, c);
    size_t p = 0;
    u64 jpegs = 0;
    for (size_t i = 0; i < st.n; i++) {
        Stream *s = &st.s[i];
        if (s->org > n - p || s->n > n - p - s->org) CORRUPT(e);
        s->off = p + s->org;
        p = s->off + s->n;
        /* a JPEG is not smaller than its headers; this also bounds the time they can take */
        if (s->kind == K_JPEG && (s->a < s->n || (jpegs += s->a) > org)) CORRUPT(e);
    }
    int cnt = 0;
    Job J = { t, n, st.s, make_batches(e, st.s, st.n, &cnt), max_scratch, NULL, org, 0, 0 };
    if ((u64)cnt != nb) CORRUPT(e);
    if (threads < 2 || cnt < 2) J.dst = out;
    for (int i = 0; i < cnt; i++) {
        if (len[i] > sn) CORRUPT(e);
        J.bat[i].in_n = (size_t)len[i];
        J.bat[i].in = (u8 *)(uintptr_t)rd_bytes(&r, (size_t)len[i]);
    }
    if (r.pos != sn) CORRUPT(e);
    sch_parallel(threads, cnt, decode_batch, &J);
    for (size_t i = 0; i < st.n; i++) sch_adopt(e, st.s[i].raw);
    for (int i = 0; i < cnt; i++) if (J.bat[i].err) sch_fail(e, J.bat[i].err);
    if (!J.dst) {                                   /* put the pieces together */
        J.done = 0;
        for (size_t i = 0; i < st.n; i++) {
            copy_gap(e, &J, out, st.s[i].off);
            if (st.s[i].orglen > org - J.done) CORRUPT(e);
            memcpy(out + J.done, st.s[i].raw, st.s[i].orglen);
            J.done += st.s[i].orglen;
            J.at += st.s[i].n;
            sch_free(e, st.s[i].raw);
        }
    }
    copy_gap(e, &J, out, n);
    if (J.done != org) CORRUPT(e);
    sch_free(e, J.bat);
    sch_free(e, st.s);
    sch_free(e, len);
}
