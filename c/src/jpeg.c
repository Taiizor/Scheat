/* JPEG: entropy decoding, coefficient model, exact re-encoding.
 * The coefficient model builds on ideas from PackJPG and Lepton: neighbouring
 * blocks predict magnitudes, and pixels should continue across block edges.
 * Copyright (c) 2026 Taiizor. MIT License. */
#include "jpeg.h"

static const u8 ZZ[64] = {  /* zigzag -> natural order (row * 8 + column) */
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63 };

typedef struct { u8 bits[17], val[256]; u16 code[256]; u8 size[256]; int ok; i32 maxcode[18], delta[17]; } Huff;
typedef struct { int id, h, v, tq; u32 bw, bh, rw, rh; i16 *coef; } Comp; /* bw x bh blocks stored, rw x rh real */
typedef struct { int n, ci[4], td[4], ta[4], ss, se, ah, al; } Scan;
#define MAX_SCANS 200
struct Jpeg {
    Env *e;
    int nc, prog, pad;                          /* pad: fill bit before markers, -1: not seen yet */
    u64 coef_bytes, max_coef;
    u32 w, h, mcux, mcuy, ri;
    int hmax, vmax;
    Comp c[4];
    u16 q[4][64];                               /* natural order */
    Huff dc[4], ac[4];
};

/* ---------- entropy coded segments ---------- */
typedef struct { const u8 *b; size_t n, pos; u32 acc; int cnt, bad, pad; } JR;
static void jr_fill(JR *r) {
    while (r->cnt <= 24) {
        u32 v = 0;
        if (r->pos < r->n) {
            if (r->b[r->pos] != 0xff) v = r->b[r->pos++];
            else if (r->pos + 1 < r->n && r->b[r->pos + 1] == 0) { v = 0xff; r->pos += 2; }
            else { r->bad++; if (r->bad > 16) return; } /* a marker: feed zeros, notice later */
        } else { r->bad++; if (r->bad > 16) return; }
        r->acc |= v << (24 - r->cnt);
        r->cnt += 8;
    }
}
static u32 jr_get(JR *r, int k) {
    if (!k) return 0;
    if (r->cnt < k) jr_fill(r);
    const u32 v = r->acc >> (32 - k);
    r->acc <<= k;
    r->cnt -= k;
    if (r->cnt < 0) { r->cnt = 0; r->bad = 99; }
    return v;
}
/* Leave the entropy coded data: the unread bits must be padding. Returns 0 on trouble. */
static int jr_align(JR *r) {
    const int over = r->bad > 16 ? 99 : r->bad;     /* bytes invented by jr_fill */
    int left = r->cnt - over * 8;
    if (left < 0) return 0;
    while (left >= 8) {                              /* give back whole bytes */
        r->pos -= r->b[r->pos - 1] == 0 && r->pos >= 2 && r->b[r->pos - 2] == 0xff ? 2 : 1;
        left -= 8;
    }
    if (left) {
        const u32 v = r->acc >> (32 - left), ones = (1u << left) - 1;
        if (v && v != ones) return 0;
        const int p = v ? 1 : 0;
        if (r->pad >= 0 && r->pad != p) return 0;
        r->pad = p;
    }
    r->acc = 0;
    r->cnt = r->bad = 0;
    return 1;
}
typedef struct { Buf *out; u64 acc; int cnt; } JW;
static void jw_put(JW *w, u32 v, int k) {
    w->acc = w->acc << k | (v & (u32)((1ull << k) - 1));
    w->cnt += k;
    while (w->cnt >= 8) {
        const unsigned x = (unsigned)(w->acc >> (w->cnt - 8)) & 255;
        buf_u8(w->out, x);
        if (x == 255) buf_u8(w->out, 0);
        w->cnt -= 8;
    }
}
static void jw_align(JW *w, int pad) { if (w->cnt) jw_put(w, pad ? 255 : 0, 8 - w->cnt); }

static int huff_build(Huff *h) {
    int k = 0;
    i32 code = 0;
    memset(h->size, 0, sizeof h->size);
    for (int l = 1; l <= 16; l++) {
        h->delta[l] = k - code;
        for (int i = 0; i < h->bits[l]; i++, k++, code++) {
            if (h->size[h->val[k]]) return 0;       /* a symbol with two codes could not be rebuilt */
            h->code[h->val[k]] = (u16)code;
            h->size[h->val[k]] = (u8)l;
        }
        h->maxcode[l] = h->bits[l] ? code - 1 : -1;
        if (code > 1 << l) return 0;
        code <<= 1;
    }
    h->ok = 1;
    return 1;
}
static int huff_get(JR *r, const Huff *h) {
    if (r->cnt < 16) jr_fill(r);
    i32 code = 0;
    for (int l = 1; l <= 16; l++) {
        code = (i32)(r->acc >> (32 - l));
        if (code <= h->maxcode[l]) {
            r->acc <<= l;
            r->cnt -= l;
            if (r->cnt < 0) { r->bad = 99; r->cnt = 0; }
            return h->val[(code + h->delta[l]) & 255];
        }
    }
    r->bad = 99;
    return 0;
}
static i32 extend(u32 v, int s) { return s && v < 1u << (s - 1) ? (i32)v - (1 << s) + 1 : (i32)v; }
static int bitlen(u32 v) { return v ? ilog2_u32(v) + 1 : 0; }

/* One pass over a scan, either reading (r) or writing (w) entropy coded data */
typedef struct {
    Jpeg *j;
    const Scan *s;
    JR *r;
    JW *w;
    i32 pred[4];
    u32 eobrun, nbits;                              /* writing: pending end-of-band run, correction bits */
    u8 corr[1100];
} Pass;

static void put_sym(Pass *p, const Huff *h, int sym) {
    if (!h->size[sym]) CORRUPT(p->j->e);
    jw_put(p->w, h->code[sym], h->size[sym]);
}
static int read_dc(Pass *p, int k, i16 *b) {
    const Scan *s = p->s;
    if (s->ah) { if (jr_get(p->r, 1)) b[0] = (i16)(b[0] | 1 << s->al); return 1; }
    const int t = huff_get(p->r, &p->j->dc[s->td[k]]);
    if (t > 15) return 0;
    p->pred[k] += extend(jr_get(p->r, t), t);
    const i64 v = (i64)p->pred[k] * (1 << s->al);
    if (v > 32767 || v < -32768) return 0;
    b[0] = (i16)v;
    return 1;
}
static void write_dc(Pass *p, int k, const i16 *b) {
    const Scan *s = p->s;
    const i32 v = b[0] >> s->al;                    /* arithmetic shift */
    if (s->ah) { jw_put(p->w, (u32)v & 1, 1); return; }
    const i32 d = v - p->pred[k];
    p->pred[k] = v;
    const int t = bitlen((u32)(d < 0 ? -d : d));
    if (t > 16) CORRUPT(p->j->e);
    put_sym(p, &p->j->dc[s->td[k]], t);
    if (t) jw_put(p->w, (u32)(d < 0 ? d - 1 : d), t);
}
static int read_ac(Pass *p, const Huff *h, i16 *b) { /* sequential, or first pass of a band */
    const Scan *s = p->s;
    if (p->eobrun) { p->eobrun--; return 1; }
    for (int k = s->ss ? s->ss : 1; k <= s->se; k++) {
        const int rs = huff_get(p->r, h), run = rs >> 4, z = rs & 15;
        if (!z) {
            if (run == 15) { k += 15; continue; }
            if (run && !p->j->prog) return 0;
            p->eobrun = (1u << run) - 1 + jr_get(p->r, run);
            break;
        }
        k += run;
        if (k > s->se) return 0;
        const i64 v = (i64)extend(jr_get(p->r, z), z) * (1 << s->al);
        if (v > 32767 || v < -32767) return 0;
        b[ZZ[k]] = (i16)v;
    }
    return 1;
}
static void flush_eob(Pass *p, const Huff *h) {
    if (p->eobrun) {
        const int n = bitlen(p->eobrun) - 1;
        put_sym(p, h, n << 4);
        if (n) jw_put(p->w, p->eobrun, n);
        p->eobrun = 0;
    }
    for (u32 i = 0; i < p->nbits; i++) jw_put(p->w, p->corr[i], 1);
    p->nbits = 0;
}
static void write_ac(Pass *p, const Huff *h, const i16 *b) {
    const Scan *s = p->s;
    int run = 0;
    for (int k = s->ss ? s->ss : 1; k <= s->se; k++) {
        const i32 v = b[ZZ[k]];
        const u32 m = (u32)(v < 0 ? -v : v) >> s->al;
        if (!m) { run++; continue; }
        if (p->j->prog) flush_eob(p, h);
        for (; run > 15; run -= 16) put_sym(p, h, 0xf0);
        const int t = bitlen(m);
        put_sym(p, h, run << 4 | (t & 15));
        jw_put(p->w, v < 0 ? ~m : m, t);
        run = 0;
    }
    if (!run) return;
    if (!p->j->prog) put_sym(p, h, 0);
    else if (++p->eobrun == 0x7fff) flush_eob(p, h);
}
static int read_refine(Pass *p, const Huff *h, i16 *b) {
    const Scan *s = p->s;
    const i16 p1 = (i16)(1 << s->al), m1 = (i16)-p1;
    int k = s->ss;
#define CORRECT(x) do { i16 *q = (x); if (jr_get(p->r, 1) && !((*q < 0 ? -*q : *q) & p1)) *q = (i16)(*q + (*q >= 0 ? p1 : m1)); } while (0)
    if (!p->eobrun) {
        for (; k <= s->se; k++) {
            const int rs = huff_get(p->r, h);
            int run = rs >> 4, z = rs & 15;
            i16 v = 0;
            if (z) {
                if (z != 1) return 0;
                v = jr_get(p->r, 1) ? p1 : m1;
            } else if (run != 15) { p->eobrun = (1u << run) + jr_get(p->r, run); break; }
            for (; k <= s->se; k++) {
                i16 *x = &b[ZZ[k]];
                if (*x) CORRECT(x);
                else if (--run < 0) break;
            }
            if (z) { if (k > s->se) return 0; b[ZZ[k]] = v; }
            if (p->r->bad > 16) return 0;
        }
    }
    if (p->eobrun) {
        for (; k <= s->se; k++) if (b[ZZ[k]]) CORRECT(&b[ZZ[k]]);
        p->eobrun--;
    }
#undef CORRECT
    return 1;
}
static void write_refine(Pass *p, const Huff *h, const i16 *b) {
    const Scan *s = p->s;
    int run = 0, last = 0;
    u32 nb = 0;
    u8 own[64];
#define MAG(k) ((u32)(b[ZZ[k]] < 0 ? -b[ZZ[k]] : b[ZZ[k]]) >> s->al)
    for (int k = s->ss; k <= s->se; k++) if (MAG(k) == 1) last = k;
    for (int k = s->ss; k <= s->se; k++) {
        const u32 m = MAG(k);
        if (!m) { run++; continue; }
        while (run > 15 && k <= last) {
            flush_eob(p, h);
            put_sym(p, h, 0xf0);
            run -= 16;
            for (u32 i = 0; i < nb; i++) jw_put(p->w, own[i], 1);
            nb = 0;
        }
        if (m > 1) { own[nb++] = (u8)(m & 1); continue; }
        flush_eob(p, h);
        put_sym(p, h, run << 4 | 1);
        jw_put(p->w, b[ZZ[k]] < 0 ? 0 : 1, 1);
        for (u32 i = 0; i < nb; i++) jw_put(p->w, own[i], 1);
        nb = 0;
        run = 0;
    }
#undef MAG
    if (run || nb) {
        memcpy(p->corr + p->nbits, own, nb);
        p->nbits += nb;
        if (++p->eobrun == 0x7fff || p->nbits > 937) flush_eob(p, h); /* limits of libjpeg */
    }
}
static int do_block(Pass *p, int k, i16 *b) {
    const Scan *s = p->s;
    const Huff *h = &p->j->ac[s->ta[k]];
    if (p->r) {
        if (!s->ss && !read_dc(p, k, b)) return 0;
        if (s->se && !(s->ah ? read_refine(p, h, b) : read_ac(p, h, b))) return 0;
        return p->r->bad <= 16;
    }
    if (!s->ss) write_dc(p, k, b);
    if (s->se) { if (s->ah) write_refine(p, h, b); else write_ac(p, h, b); }
    return 1;
}
static int restart(Pass *p, u32 *left, int *rst) {      /* called before every MCU */
    Jpeg *j = p->j;
    if (!j->ri || (*left)--) return 1;
    *left = j->ri - 1;
    if (p->r) {
        JR *r = p->r;
        if (p->eobrun || !jr_align(r) || r->pos + 2 > r->n || r->b[r->pos] != 0xff || r->b[r->pos + 1] != 0xd0 + *rst) return 0;
        r->pos += 2;
    } else {
        if (p->s->se) flush_eob(p, &j->ac[p->s->ta[0]]);
        jw_align(p->w, j->pad);
        buf_u8(p->w->out, 0xff);
        buf_u8(p->w->out, 0xd0u + (unsigned)*rst);
    }
    *rst = (*rst + 1) & 7;
    p->eobrun = 0;
    memset(p->pred, 0, sizeof p->pred);
    return 1;
}
static int run_scan(Jpeg *j, const Scan *s, JR *r, JW *w) {
    Pass *p = sch_alloc(j->e, sizeof *p);
    p->j = j; p->s = s; p->r = r; p->w = w;
    u32 left = j->ri;
    int rst = 0, ok = 1;
    if (s->n == 1) {
        Comp *c = &j->c[s->ci[0]];
        for (u32 y = 0; ok && y < c->rh; y++)
            for (u32 x = 0; ok && x < c->rw; x++)
                ok = restart(p, &left, &rst) && do_block(p, 0, c->coef + ((size_t)y * c->bw + x) * 64);
    } else {
        for (u32 my = 0; ok && my < j->mcuy; my++)
            for (u32 mx = 0; ok && mx < j->mcux; mx++) {
                ok = restart(p, &left, &rst);
                for (int k = 0; ok && k < s->n; k++) {
                    Comp *c = &j->c[s->ci[k]];
                    for (u32 v = 0; ok && v < (u32)c->v; v++)
                        for (u32 h = 0; ok && h < (u32)c->h; h++)
                            ok = do_block(p, k, c->coef + ((size_t)(my * (u32)c->v + v) * c->bw + (size_t)mx * (u32)c->h + h) * 64);
                }
            }
    }
    if (ok) {
        if (r) ok = !p->eobrun && jr_align(r);
        else { if (s->se) flush_eob(p, &j->ac[s->ta[0]]); jw_align(w, j->pad); }
    }
    sch_free(j->e, p);
    return ok;
}

/* ---------- markers ---------- */
/* Handles one marker segment (b: after the marker, n: up to the segment's end).
 * Returns 0: unsupported, 1: fine, 2: a scan starts (described in *s). */
static int segment(Jpeg *j, int marker, const u8 *b, size_t n, Scan *s, size_t org) {
    if (marker == 0xdb) {
        for (size_t i = 0; i < n;) {
            const int t = b[i] & 15, wide = b[i] >> 4;
            i++;
            if (t > 3 || wide > 1 || i + (wide ? 128u : 64u) > n) return 0;
            for (int k = 0; k < 64; k++, i += (size_t)wide + 1) j->q[t][ZZ[k]] = (u16)(wide ? be16(b + i) : b[i]);
        }
        return 1;
    }
    if (marker == 0xc4) {
        for (size_t i = 0; i < n;) {
            const int t = b[i] & 15, cls = b[i] >> 4;
            u32 total = 0;
            if (t > 3 || cls > 1 || i + 17 > n) return 0;
            Huff *h = cls ? &j->ac[t] : &j->dc[t];
            h->bits[0] = 0;
            for (int l = 1; l <= 16; l++) total += h->bits[l] = b[i + (size_t)l];
            i += 17;
            if (total > 256 || i + total > n) return 0;
            memset(h->val, 0, sizeof h->val);
            memcpy(h->val, b + i, total);
            i += total;
            if (!huff_build(h)) return 0;
        }
        return 1;
    }
    if (marker == 0xdd) { if (n != 2) return 0; j->ri = be16(b); return 1; }
    if (marker >= 0xc0 && marker <= 0xc2) {
        if (j->nc || n < 6 || b[0] != 8) return 0;
        j->prog = marker == 0xc2;
        j->h = be16(b + 1);
        j->w = be16(b + 3);
        const int nc = b[5];
        if (!j->w || !j->h || nc < 1 || nc > 4 || n != 6 + 3 * (size_t)nc) return 0;
        u64 blocks = 0;
        j->hmax = j->vmax = 1;
        for (int i = 0; i < nc; i++) {
            Comp *c = &j->c[i];
            c->id = b[6 + 3 * i];
            c->h = b[7 + 3 * i] >> 4;
            c->v = b[7 + 3 * i] & 15;
            c->tq = b[8 + 3 * i];
            if (c->h < 1 || c->h > 4 || c->v < 1 || c->v > 4 || c->tq > 3) return 0;
            if (c->h > j->hmax) j->hmax = c->h;
            if (c->v > j->vmax) j->vmax = c->v;
        }
        const u32 mw = 8u * (u32)j->hmax, mh = 8u * (u32)j->vmax;
        j->mcux = (j->w + mw - 1) / mw;
        j->mcuy = (j->h + mh - 1) / mh;
        for (int i = 0; i < nc; i++) {
            Comp *c = &j->c[i];
            c->bw = j->mcux * (u32)c->h;
            c->bh = j->mcuy * (u32)c->v;
            c->rw = ((j->w * (u32)c->h + (u32)j->hmax - 1) / (u32)j->hmax + 7) / 8;
            c->rh = ((j->h * (u32)c->v + (u32)j->vmax - 1) / (u32)j->vmax + 7) / 8;
            blocks += (u64)c->bw * c->bh;
        }
        /* fewer than two bits per block are not plausible; this bounds the decoder's memory and time */
        if (blocks * 128 > (u64)org * 512 + (1u << 20) || blocks * 128 > j->max_coef) return 0;
        j->coef_bytes = blocks * 128;
        for (int i = 0; i < nc; i++) j->c[i].coef = sch_alloc(j->e, (size_t)j->c[i].bw * j->c[i].bh * 128);
        j->nc = nc;
        return 1;
    }
    if (marker == 0xda) {
        if (!j->nc || n < 6 || b[0] < 1 || b[0] > 4 || n != 4 + 2 * (size_t)b[0]) return 0;
        s->n = b[0];
        u32 units = 0;
        for (int i = 0; i < s->n; i++) {
            int k = 0;
            while (k < j->nc && j->c[k].id != b[1 + 2 * i]) k++;
            if (k == j->nc) return 0;
            for (int m = 0; m < i; m++) if (s->ci[m] == k) return 0;
            s->ci[i] = k;
            s->td[i] = b[2 + 2 * i] >> 4;
            s->ta[i] = b[2 + 2 * i] & 15;
            if (s->td[i] > 3 || s->ta[i] > 3) return 0;
            units += (u32)(j->c[k].h * j->c[k].v);
        }
        if (s->n > 1 && units > 10) return 0;
        const u8 *t = b + 1 + 2 * s->n;
        s->ss = t[0]; s->se = t[1]; s->ah = t[2] >> 4; s->al = t[2] & 15;
        if (!j->prog) { if (s->ss || s->se != 63 || s->ah || s->al) return 0; }
        else if (s->ss > s->se || s->se > 63 || s->al > 13 || (s->ah && s->ah != s->al + 1) || (!s->ss && s->se) || (s->ss && s->n > 1)) return 0;
        for (int i = 0; i < s->n; i++) {
            if (!s->ss && !s->ah && !j->dc[s->td[i]].ok) return 0;
            if (s->se && !j->ac[s->ta[i]].ok) return 0;
        }
        return 2;
    }
    /* other SOF types: lossless, hierarchical, arithmetic coding; DNL */
    if ((marker >= 0xc3 && marker <= 0xcf) || marker == 0xdc) return 0;
    return marker >= 0xc0;
}

void jpeg_free(Env *e, Jpeg *j) {
    if (!j) return;
    for (int i = 0; i < 4; i++) sch_free(e, j->c[i].coef);
    sch_free(e, j);
}
int jpeg_pad(const Jpeg *j) { return j->pad; }
u64 jpeg_coef_bytes(const Jpeg *j) { return j->coef_bytes; }

Jpeg *jpeg_parse(Env *e, const u8 *b, size_t n, size_t *used, Buf *head) {
    if (n < 4 || b[0] != 0xff || b[1] != 0xd8 || b[2] != 0xff) return NULL;
    Jpeg *j = sch_alloc(e, sizeof *j);
    j->e = e;
    j->max_coef = 1u << 30;
    int pad = -1, scans = 0;
    size_t p = 2;
    const size_t start = head->n;
    buf_put(head, b, 2);
    for (;;) {
        if (p + 4 > n + 2 || p + 2 > n || b[p] != 0xff) break;
        const int m = b[p + 1];
        if (m == 0xd9) {
            if (!scans) break;
            buf_put(head, b + p, 2);
            *used = p + 2;
            j->pad = pad < 0 ? 1 : pad;
            return j;
        }
        if (m == 0xff || m < 0xc0 || (m >= 0xd0 && m <= 0xd8) || p + 4 > n) break;
        const size_t l = be16(b + p + 2);
        if (l < 2 || p + 2 + l > n) break;
        Scan s = { 0, { 0, 0, 0, 0 }, { 0, 0, 0, 0 }, { 0, 0, 0, 0 }, 0, 0, 0, 0 };
        const int r = segment(j, m, b + p + 4, l - 2, &s, n);
        if (!r) break;
        buf_put(head, b + p, 2 + l);
        p += 2 + l;
        if (r == 2) {
            JR jr = { b, n, p, 0, 0, 0, pad };
            const int fine = ++scans <= MAX_SCANS && run_scan(j, &s, &jr, NULL);
            if (!fine) { p = jr.pos; break; }
            pad = jr.pad;
            p = jr.pos;
        }
    }
    head->n = start;
    *used = p;                                      /* how far we got: lets the caller limit its effort */
    jpeg_free(e, j);
    return NULL;
}

/* Walks the header bytes; calls run_scan for every scan if out is given */
static void walk(Jpeg *j, const u8 *b, size_t n, size_t org, Buf *out) {
    Env *e = j->e;
    size_t p = 2;
    int scans = 0;
    if (n < 4) CORRUPT(e);
    if (out) buf_put(out, b, 2);
    for (;;) {
        if (p + 2 > n || b[p] != 0xff) CORRUPT(e);
        const int m = b[p + 1];
        if (m == 0xd9) {
            if (p + 2 != n) CORRUPT(e);
            if (out) buf_put(out, b + p, 2);
            return;
        }
        if (p + 4 > n) CORRUPT(e);
        const size_t l = be16(b + p + 2);
        if (l < 2 || p + 2 + l > n) CORRUPT(e);
        Scan s = { 0, { 0, 0, 0, 0 }, { 0, 0, 0, 0 }, { 0, 0, 0, 0 }, 0, 0, 0, 0 };
        const int is_sof = m >= 0xc0 && m <= 0xc2;
        const int r = out && is_sof ? 1 : segment(j, m, b + p + 4, l - 2, &s, org);
        if (!r || (r == 2 && ++scans > MAX_SCANS)) CORRUPT(e);
        if (out) buf_put(out, b + p, 2 + l);
        p += 2 + l;
        if (r == 2 && out) { JW w = { out, 0, 0 }; run_scan(j, &s, NULL, &w); }
    }
}
Jpeg *jpeg_from_header(Env *e, const u8 *head, size_t n, size_t org, int pad, u64 max_coef) {
    Jpeg *j = sch_alloc(e, sizeof *j);
    j->e = e;
    j->max_coef = max_coef;
    j->pad = pad;
    walk(j, head, n, org, NULL);
    if (!j->nc) CORRUPT(e);
    return j;
}
void jpeg_write(Jpeg *j, const u8 *head, size_t n, Buf *out) {
    /* tables may be redefined between scans: replay them from the start */
    for (int i = 0; i < 4; i++) j->dc[i].ok = j->ac[i].ok = 0;
    j->ri = 0;
    walk(j, head, n, 0, out);
}

/* ---------- coefficient model ---------- */
#define JN 7                    /* contexts per decision */
#define JBITS 16
#define JSEL 64
typedef struct { u16 p, n; } Cell;
typedef struct {
    Rc *c;
    Cell t[JN][1 << JBITS];
    i32 w[JSEL][JN + 1];
    u32 h[JN], hs[JN];          /* context hashes: magnitude, sign */
    Prob low[16][16];
} JM;

static int jbit(JM *m, const u32 *h, u32 node, int sel, int bit) {
    static const u16 rate[33] = {
        32768, 21845, 16384, 13107, 10923, 9362, 8192, 7282, 6554, 5958, 5461, 5041, 4681, 4369, 4096, 3855, 3641,
        3449, 3277, 3121, 2979, 2849, 2731, 2621, 2521, 2427, 2341, 2260, 2185, 2114, 2048, 1986, 700 };
    Cell *q[JN];
    i32 x[JN + 1], *w = m->w[sel], s = 0;
    for (int i = 0; i < JN; i++) {
        q[i] = &m->t[i][(h[i] + node * 0x9E3779B1u) * 0x2545F491u >> (32 - JBITS)];
        x[i] = q[i]->n > 2 ? stretch16(q[i]->p) : stretch16(q[i]->p) * q[i]->n >> 2;
        s += w[i] * x[i] >> 10;
    }
    x[JN] = 64;
    s += w[JN] * x[JN] >> 10;
    int p = squash14(s);
    const int p1 = p < 24 ? 24 : p > 65512 ? 65512 : p;
    bit = rc_bit(m->c, (u32)p1, bit);
    const i32 y = bit ? 65535 : 0, e = (y - p) * 700 >> 10;
    for (int i = 0; i <= JN; i++) {
        i32 v = w[i] + ((x[i] * e + 8192) >> 14);
        w[i] = v > 1 << 19 ? 1 << 19 : v < -(1 << 19) ? -(1 << 19) : v;
    }
    for (int i = 0; i < JN; i++) {
        q[i]->p = (u16)(q[i]->p + ((y - q[i]->p) * (i32)rate[q[i]->n] >> 16));
        if (q[i]->n < 32) q[i]->n++;
    }
    return bit;
}
static void ctx(u32 *h, int i, u32 a, u32 b, u32 c, u32 d) {
    h[i] = (((a * 0x2F0B4C47u ^ b) * 0x3D4D51CBu ^ c) * 0x5BD1E995u ^ d) * 0x2C9277B5u + (u32)i;
}
static int jtree(JM *m, int nbits, int sel, int v) {
    int r = 1;
    for (int b = nbits - 1; b >= 0; b--) r = r * 2 + jbit(m, m->h, (u32)r + 64, sel, v >> b & 1);
    return r - (1 << nbits);
}
/* sel: decision family (0..7); each family has its own mixer weights */
static i32 jvalue(JM *m, int fam, i32 v) {
    const int f = fam * 8;
    if (!jbit(m, m->h, 0, f, v != 0)) return 0;
    const int neg = jbit(m, m->hs, 1, f + 1, v < 0);
    const u32 u = (u32)(v < 0 ? -v : v);
    int n = 0, k = bitlen(u) - 1;                   /* u = 1..32768 */
    while (n < 15 && jbit(m, m->h, 2 + (u32)n, f + 2 + (n > 3 ? 3 : n), k > n)) n++;
    u32 r = 1;
    for (int b = n - 1; b >= 0; b--) {
        const int bit = (int)(u >> b & 1);
        if (b >= n - 2) r = r * 2 + (u32)jbit(m, m->h, 20 + (u32)n * 4 + (r & 3), f + 6 + (b < n - 1), bit);
        else r = r * 2 + (u32)rc_prob(m->c, &m->low[n][b], bit);
    }
    return neg ? -(i32)r : (i32)r;
}
static u32 mag(i32 v) { return (u32)(v < 0 ? -v : v); }
static u32 bucket(u32 v) {                           /* 0 1 2 3 4 5-6 7-9 10-14 15-22 ... */
    static const u16 lim[14] = { 1, 2, 3, 4, 5, 7, 10, 15, 23, 36, 60, 110, 250, 700 };
    u32 k = 0;
    while (k < 14 && v >= lim[k]) k++;
    return k;
}
static int sgn(i32 v) { return v > 0 ? 1 : v < 0 ? 2 : 0; }

/* Pixels should continue across the edge to the block above (or to the left):
 * predicts a coefficient of the first row (column) from the rest of its column (row). */
static i32 edge_predict(const i16 *b, const i16 *nb, const u16 *q, int k, int step) {
    i64 s = 0;
    for (int i = 1; i < 8; i++) {
        const int x = k + i * step;
        s += ((i & 1 ? -(i64)nb[x] : (i64)nb[x]) - b[x]) * q[x];
    }
    return (i32)((i64)nb[k] * q[k] + (s * 181 >> 7));
}
static i32 div_round(i64 a, i32 q) { return (i32)(a >= 0 ? (a + q / 2) / q : -((-a + q / 2) / q)); }

static void code_component(Jpeg *j, JM *m, int ci) {
    Env *e = j->e;
    Comp *c = &j->c[ci];
    const u16 *q0 = j->q[c->tq];
    const int dec = m->c->mode == RC_DEC;
    const size_t bw = c->bw;
    u16 q[64];
    for (int i = 0; i < 64; i++) q[i] = q0[i] ? q0[i] : 1;
    /* a component with the same layout, coded before, is a good hint (Cb for Cr) */
    const Comp *o = ci && j->c[ci - 1].bw == c->bw && j->c[ci - 1].bh == c->bh ? &j->c[ci - 1] : NULL;
    static const i16 zero[64];
    u8 *cnt = sch_alloc(e, bw * 2 + 2), *res = sch_alloc(e, bw * 2 + 2); /* two rows: interior count, DC error */
    u8 inner[49];
    int ni = 0;
    for (int k = 0; k < 64; k++) if (ZZ[k] >> 3 && ZZ[k] & 7) inner[ni++] = ZZ[k];
    const u32 cc = ci > 2 ? 2 : (u32)ci;

    for (u32 y = 0; y < c->bh; y++)
        for (u32 x = 0; x < bw; x++) {
            i16 *b = c->coef + (y * bw + x) * 64;
            const i16 *A = y ? b - bw * 64 : zero, *L = x ? b - 64 : zero, *AL = y && x ? b - bw * 64 - 64 : zero;
            const i16 *O = o ? o->coef + (y * bw + x) * 64 : zero;
            const size_t now = (y & 1) * bw, old = (~y & 1) * bw;
            const u32 cA = y ? cnt[old + x] : 0, cL = x ? cnt[now + x - 1] : 0, cAL = y && x ? cnt[old + x - 1] : 0, cAR = y && x + 1 < bw ? cnt[old + x + 1] : cA;
            const u32 avg = y && x ? (cA + cL + 1) / 2 : cA + cL;
            u32 cO = 0;
            if (o) for (int k = 0; k < 49; k++) cO += O[inner[k]] != 0;

            /* 1. how many of the 7x7 high frequencies are used? */
            int nz = 0;
            if (!dec) for (int k = 0; k < 49; k++) nz += b[inner[k]] != 0;
            ctx(m->h, 0, 1, cc, avg, 0);
            ctx(m->h, 1, 2, cc, cA, cL);
            ctx(m->h, 2, 3, cc, bucket(cA), bucket(cAR));
            ctx(m->h, 3, 4, cc, cO, bucket(avg));
            ctx(m->h, 4, 5, cc, bucket(cAL), bucket(avg) << 4 | bucket(cAR));
            ctx(m->h, 5, 6, cc, (cA + cL + cAL + cAR) / 2, 0);
            ctx(m->h, 6, 7, cc, cL, bucket(cO));
            nz = jtree(m, 6, 56, nz);
            if (nz > 49) CORRUPT(e);
            cnt[now + x] = (u8)nz;
            const u32 nzb = bucket((u32)nz);

            /* 2. those coefficients */
            u32 p1 = 0, p2 = 0;
            for (int k = 0, left = nz; k < 49 && left; k++) {
                const int z = inner[k];
                const u32 a = mag(A[z]), l = mag(L[z]), al = mag(AL[z]), ot = mag(O[z]);
                /* already coded neighbours inside this block (the first row and column come later) */
                const i32 bl = (z & 7) > 1 ? b[z - 1] : 0, bu = z > 15 ? b[z - 8] : 0, bd = (z & 7) > 1 && z > 15 ? b[z - 9] : 0;
                const u32 near = (a * 13 + l * 13 + al * 6 + 8) / 16, in = mag(bl) + mag(bu);
                const u32 left_b = left > 12 ? 12 + (u32)left / 8 : (u32)left, pos = cc << 6 | (u32)k;
                ctx(m->h, 0, pos, 10, left_b, bucket(near));
                ctx(m->h, 1, pos, 11, a > 15 ? 15 : a, l > 15 ? 15 : l);
                ctx(m->h, 2, pos, 12, left_b, bucket(p1) << 4 | bucket(p2));
                ctx(m->h, 3, pos, 13, bucket(in), bucket(near));
                ctx(m->h, 4, pos, 14, bucket(ot), bucket(near) << 4 | (left_b > 7 ? 7 : left_b));
                ctx(m->h, 5, cc, 15, (u32)left << 6 | (u32)(49 - k), bucket(near + p1));
                ctx(m->h, 6, pos, 16, nzb, bucket(in + p1 + p2));
                for (int i = 0; i < JN; i++) ctx(m->hs, i, i < 6 ? pos : cc, 20 + (u32)i, (u32)sgn(A[z]) * 3 + (u32)sgn(L[z]),
                    i == 0 ? 0 : i == 1 ? (u32)sgn(O[z]) : i == 2 ? (u32)sgn(AL[z]) : i == 3 ? (u32)sgn(bl) * 3 + (u32)sgn(bu) : i == 4 ? (u32)sgn(bd) : (u32)k % 7);
                const i32 v = jvalue(m, 0, b[z]);
                if (dec) b[z] = (i16)v;
                if (v) left--;
                p2 = p1;
                p1 = mag(v);
            }

            /* 3. first row and first column, predicted from the neighbour they touch */
            for (int dir = 0; dir < 2; dir++) {
                const int step = dir ? 8 : 1, other = dir ? 1 : 8;     /* dir 0: row 0, touches the block above */
                const i16 *N = dir ? L : A, *M = dir ? A : L;
                const int have = dir ? x > 0 : y > 0;
                int n = 0;
                u32 nN = 0, nM = 0, nO = 0;
                for (int k = 1; k < 8; k++) {
                    n += !dec && b[k * step] != 0;
                    nN += N[k * step] != 0;
                    nM += M[k * step] != 0;
                    nO += O[k * step] != 0;
                }
                const u32 base = cc << 1 | (u32)dir;
                ctx(m->h, 0, base, 30, nN, nM);
                ctx(m->h, 1, base, 31, nN, nzb);
                ctx(m->h, 2, base, 32, nM, nzb);
                ctx(m->h, 3, base, 33, nO, nN);
                ctx(m->h, 4, base, 34, nN + nM, nzb);
                ctx(m->h, 5, base, 35, nzb, avg);
                ctx(m->h, 6, base, 36, nzb, 0);
                n = jtree(m, 3, 57 + dir, n);
                for (int k = 1, left = n; k < 8 && left; k++) {
                    const int z = k * step;
                    const i32 pr = have ? div_round(edge_predict(b, N, q, z, other), q[z]) : 0;
                    const u32 pb = bucket(mag(pr)), sp = (u32)sgn(pr), pos = base << 3 | (u32)k;
                    const u32 near = (mag(A[z]) + mag(L[z]) + 1) / 2, prev = k > 1 ? mag(b[z - step]) : 0;
                    ctx(m->h, 0, pos, 40, (u32)left, pb);
                    ctx(m->h, 1, pos, 41, bucket(near), pb);
                    ctx(m->h, 2, pos, 42, (u32)left, bucket(near) << 4 | bucket(prev));
                    ctx(m->h, 3, pos, 43, pb, bucket(mag(O[z])));
                    ctx(m->h, 4, pos, 44, mag(pr) > 40 ? 40 : mag(pr), (u32)left > 3);
                    ctx(m->h, 5, pos, 45, nzb, bucket(near) << 4 | bucket(prev));
                    ctx(m->h, 6, base, 46, (u32)(left == 8 - k), pb << 4 | bucket(prev));
                    for (int i = 0; i < JN; i++) ctx(m->hs, i, i & 1 ? pos : base, 50 + (u32)i, sp,
                        i < 2 ? pb : i < 4 ? (u32)sgn(N[z]) << 4 | pb : i < 6 ? (u32)sgn(O[z]) << 4 | (pb > 3) : 0);
                    const i32 v = jvalue(m, 1 + dir, b[z]);
                    if (dec) b[z] = (i16)v;
                    if (v) left--;
                }
            }

            /* 4. DC: average brightness, from both edges */
            const i32 pa = y ? edge_predict(b, A, q, 0, 8) : 0, pl = x ? edge_predict(b, L, q, 0, 1) : 0;
            i32 pred = div_round(y && x ? ((i64)pa + pl) / 2 : (i64)pa + pl, q[0]);
            pred = pred > 32767 ? 32767 : pred < -32768 ? -32768 : pred;   /* keeps the difference below 65536 */
            const u32 gap = y && x ? bucket(mag(div_round((i64)pa - pl, q[0]))) : 15;
            const u32 rA = y ? res[old + x] : 15, rL = x ? res[now + x - 1] : 15;
            ctx(m->h, 0, cc, 60, gap, 0);
            ctx(m->h, 1, cc, 61, rA, rL);
            ctx(m->h, 2, cc, 62, gap, nzb);
            ctx(m->h, 3, cc, 63, gap, rA + rL);
            ctx(m->h, 4, cc, 64, nzb, rA + rL);
            ctx(m->h, 5, cc, 65, bucket(mag(b[1]) + mag(b[8])), gap);
            ctx(m->h, 6, cc, 66, 0, 0);
            const i32 dA = y ? pa - pred * q[0] : 0;
            for (int i = 0; i < JN; i++) ctx(m->hs, i, cc, 70 + (u32)i, i < 3 ? gap : i < 5 ? (u32)sgn(dA) : 0, i & 1 ? nzb : 0);
            const i32 d = jvalue(m, 3, b[0] - pred);
            if (dec) {
                const i64 v = (i64)pred + d;
                if (v > 32767 || v < -32768) CORRUPT(e);
                b[0] = (i16)v;
            }
            res[now + x] = (u8)bucket(mag(d));
        }
    sch_free(e, cnt);
    sch_free(e, res);
}

void jpeg_code(Jpeg *j, Rc *c) {
    JM *m = sch_alloc(j->e, sizeof *m);
    m->c = c;
    for (int i = 0; i < JN; i++) for (int k = 0; k < 1 << JBITS; k++) m->t[i][k].p = 32768;
    for (int i = 0; i < JSEL; i++) for (int k = 0; k < JN; k++) m->w[i][k] = 65536 / 4;
    prob_init(&m->low[0][0], 256);
    for (int i = 0; i < j->nc; i++) code_component(j, m, i);
    sch_free(j->e, m);
}
