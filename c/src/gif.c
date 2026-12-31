/* GIF: LZW decoding and exact re-encoding.
 * Copyright (c) 2026 Taiizor. MIT License. */
#include "gif.h"

struct GifModel { Prob clear[2], eoi; u32 hash[16384]; u16 used[4096]; int nused; }; /* used: places taken in hash */
GifModel *gif_model_new(Env *e) {
    GifModel *m = sch_alloc(e, sizeof *m);
    m->clear[0].fast = m->clear[0].slow = 1000;     /* clear codes are rare ... */
    m->clear[1].fast = m->clear[1].slow = 32768;    /* ... unless the table is full */
    m->eoi.fast = m->eoi.slow = 32768;
    return m;
}
void gif_parsed_free(Env *e, GifParsed *p) {
    sch_free(e, p->px);
    sch_free(e, p->clear);
    memset(p, 0, sizeof *p);
}

int gif_parse(Env *e, const u8 *b, size_t n, size_t max_px, GifParsed *p) {
    memset(p, 0, sizeof *p);
    if (n < 4 || b[0] < 2 || b[0] > 8) return 0;
    /* sub-blocks: all full except the last one */
    size_t i = 1, total = 0;
    for (;;) {
        if (i >= n) return 0;
        const size_t l = b[i];
        if (!l) break;
        if (i + 1 + l >= n) return 0;
        if (l < 255 && b[i + 1 + l]) return 0;
        total += l;
        i += 1 + l;
        p->used = i;                                /* also after a failure: bytes looked at */
    }
    if (total < 16) return 0;
    p->used = i + 1;
    p->bits = b[0];
    u8 *z = sch_alloc_raw(e, total + 4);
    for (size_t a = 1, o = 0; b[a]; a += 1 + (size_t)b[a]) { memcpy(z + o, b + a + 1, b[a]); o += b[a]; }

    u16 *prefix = sch_alloc_raw(e, 4096 * sizeof *prefix), *len = sch_alloc_raw(e, 4096 * sizeof *len);
    u8 *suffix = sch_alloc_raw(e, 4096);
    const u32 clear = 1u << b[0], eoi = clear + 1;
    size_t cap = 0, ccap = 0;
    u32 next = eoi + 1, codes = 0;
    int size = b[0] + 1, prev = -1, ok = 0;
    BitR r = { z, total, 0, 0 };
    for (u32 k = 0; k < clear; k++) { prefix[k] = 0; len[k] = 1; suffix[k] = (u8)k; }
    for (;;) {
        const u32 c = br_get(&r, size);
        if (r.bad) break;
        if (c == clear) {
            if (p->nc == ccap) p->clear = sch_grow(e, p->clear, (ccap = ccap * 2 + 16) * sizeof(u32));
            p->clear[p->nc++] = codes;
            next = eoi + 1;
            size = b[0] + 1;
            prev = -1;
            continue;
        }
        if (c == eoi) { ok = 1; break; }
        if (c > next || (c == next && (prev < 0 || next >= 4096)) || (prev < 0 && c >= clear)) break;
        codes++;
        const u32 l = c < next ? len[c] : (u32)len[prev] + 1;
        if (p->n + l > max_px) break;
        if (p->n + l > cap) p->px = sch_grow(e, p->px, cap = (cap + l) * 2);
        u32 x = c < next ? c : (u32)prev;
        size_t o = p->n + l;
        if (c == next) o--;                         /* the string that is just being defined */
        while (o > p->n) { p->px[--o] = suffix[x]; x = prefix[x]; }
        if (c == next) p->px[p->n + l - 1] = p->px[p->n];
        if (prev >= 0 && next < 4096) {
            prefix[next] = (u16)prev;
            suffix[next] = p->px[p->n];
            len[next] = (u16)(len[prev] + 1);
            next++;
        }
        if (next == 1u << size && size < 12) size++;
        prev = (int)c;
        p->n += l;
    }
    sch_free(e, z);
    sch_free(e, prefix);
    sch_free(e, len);
    sch_free(e, suffix);
    if (!ok || !p->n) { const size_t u = p->used + p->n; gif_parsed_free(e, p); p->used = u; return 0; }
    return 1;
}

/* Files can ask for this after every code, so it must not take time for an almost empty table */
static void hash_clear(GifModel *m) {
    if (m->nused > 1000) memset(m->hash, 0, sizeof m->hash);
    else for (int i = 0; i < m->nused; i++) m->hash[m->used[i]] = 0;
    m->nused = 0;
}

/* Replays a greedy LZW encoder; only the moments of the clear codes are coded */
void gif_code(Env *e, GifModel *m, Rc *c, const u8 *px, size_t n, int bits, const GifParsed *p, Buf *out) {
    BitW w = { { NULL, 0, 0, 0, e }, 0, 0 };
    if (out) { w.out = *out; buf_u8(&w.out, (unsigned)bits); }
    const size_t base = w.out.n;
    const u32 clear = 1u << bits, eoi = clear + 1;
    u32 next = eoi + 1, seen = eoi + 1, codes = 0;  /* next: encoder's table, seen: decoder's */
    size_t i = 0, ci = 0;
    int size = bits + 1, fresh = 1;
    hash_clear(m);
    for (;;) {
        /* a clear code here? (always asked, usually answered as expected) */
        while (rc_prob(c, &m->clear[next >= 4096 || !codes], p ? ci < p->nc && p->clear[ci] == codes : 0)) {
            ci++;
            bw_put(&w, clear, size);
            next = seen = eoi + 1;
            size = bits + 1;
            fresh = 1;
            hash_clear(m);
            if (w.out.n - base > n * 4 + 65536) CORRUPT(e);
        }
        if (i >= n) break;
        u32 code = px[i++];
        while (i < n) {                             /* longest known string */
            const u32 key = code << 8 | px[i];      /* entries are never 0: codes start above 5 */
            u32 h = key * 0x9E3779B1u >> 18;
            while (m->hash[h] && m->hash[h] >> 12 != key) h = (h + 1) & 16383;
            if (!m->hash[h]) {
                if (next < 4096) { m->hash[h] = key << 12 | next; m->used[m->nused++] = (u16)h; }
                next++;
                break;
            }
            code = m->hash[h] & 4095;
            i++;
        }
        bw_put(&w, code & ((1u << size) - 1), size);
        codes++;
        if (!fresh && seen < 4096) seen++;
        fresh = 0;
        if (seen == 1u << size && size < 12) size++;
    }
    bw_put(&w, eoi, size);
    bw_align(&w);
    if (!out) { sch_free(e, w.out.b); return; }
    buf_spread(&w.out, base, 255, 1, 0);            /* into sub-blocks: length, up to 255 bytes */
    for (size_t a = base; a < w.out.n; a += 256) w.out.b[a] = (u8)(min_sz(w.out.n - a, 256) - 1);
    buf_u8(&w.out, 0);
    *out = w.out;
}
