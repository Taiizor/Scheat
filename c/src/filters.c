/* Branch filter for executables, and removal of long repeats.
 * Copyright (c) 2026 Taiizor. MIT License. */
#include "layers.h"

/* ---------- branch filter ----------
 * Calls and jumps hold distances relative to their own position. Turned into
 * absolute targets, calls of the same function look the same everywhere. */
enum { ARCH_X86 = 1, ARCH_ARM64 = 2 };
typedef struct { size_t a, len; int arch; } Code;

/* Only for archives made before 1.2; now split.c does this better. The encoder walked backwards. */
static void x86_inverse(u8 *p, size_t n) {
    if (n < 5) return;
    for (size_t i = 0; i <= n - 5; i++) {
        if ((p[i] & 254) == 0xe8 && ((p[i + 4] + 1) & 254) == 0) {
            u32 v = p[i + 1] | (u32)p[i + 2] << 8 | (u32)p[i + 3] << 16;
            v -= (u32)i;
            p[i + 1] = (u8)v;
            p[i + 2] = (u8)(v >> 8);
            p[i + 3] = (u8)(v >> 16);
        }
    }
}
static void arm64(u8 *p, size_t n, int inverse) {
    for (size_t i = 0; i + 4 <= n; i += 4) {
        const u32 v = le32(p + i);
        if (v >> 26 != 0x25) continue;                      /* BL */
        const u32 t = (inverse ? v - (u32)(i >> 2) : v + (u32)(i >> 2)) & 0x3ffffff, r = 0x25u << 26 | t;
        for (int k = 0; k < 4; k++) p[i + (size_t)k] = (u8)(r >> (8 * k));
    }
}

static int code_regions(const u8 *b, size_t n, size_t i, Code *out, int max, size_t *skip) {
    int c = 0;
    const size_t m = n - i;
    const u8 *p = b + i;
    if (p[0] == 'M' && p[1] == 'Z') {                       /* Windows: PE */
        const size_t pe = le32(p + 60);
        if (pe < 64 || pe > 4096 || pe + 24 > m || memcmp(p + pe, "PE\0\0", 4)) return 0;
        const u32 mach = le16(p + pe + 4), ns = le16(p + pe + 6), opt = le16(p + pe + 20);
        const int arch = mach == 0xaa64 ? ARCH_ARM64 : 0;
        for (u32 k = 0; arch && k < ns && k < 96 && c < max; k++) {
            const size_t s = pe + 24 + opt + 40 * (size_t)k;
            if (s + 40 > m) break;
            const size_t len = le32(p + s + 16), off = le32(p + s + 20);
            if (!(le32(p + s + 36) & 0x20) || off > m) continue; /* IMAGE_SCN_CNT_CODE */
            out[c++] = (Code){ i + off, min_sz(len, m - off), arch };
        }
    } else if (!memcmp(p, "\x7f""ELF", 4) && p[5] == 1) {   /* Linux and others: little-endian ELF */
        const int w64 = p[4] == 2;
        const u32 mach = le16(p + 18);
        const int arch = mach == 183 ? ARCH_ARM64 : 0;
        const size_t ph = le32(p + (w64 ? 32 : 28)), es = le16(p + (w64 ? 54 : 42)), cnt = le16(p + (w64 ? 56 : 44));
        for (size_t k = 0; arch && k < cnt && k < 64 && c < max; k++) {
            const size_t s = ph + es * k;
            if (es < 32 || s + 56 > m) break;
            const u32 flags = le32(p + s + (w64 ? 4 : 24));
            const size_t off = le32(p + s + (w64 ? 8 : 4)), len = le32(p + s + (w64 ? 32 : 16));
            if (le32(p + s) != 1 || !(flags & 1) || off > m) continue; /* PT_LOAD, executable */
            out[c++] = (Code){ i + off, min_sz(len, m - off), arch };
        }
    } else if (le32(p) == 0xfeedfacf) {                     /* macOS: 64-bit Mach-O */
        const u32 cpu = le32(p + 4), cmds = le32(p + 16);
        const int arch = cpu == 0x0100000c ? ARCH_ARM64 : 0;
        size_t s = 32;
        for (u32 k = 0; arch && k < cmds && k < 64 && c < max; k++) {
            if (s + 72 > m) break;
            const size_t l = le32(p + s + 4);
            if (le32(p + s) == 0x19 && !memcmp(p + s + 8, "__TEXT\0", 7)) {
                const size_t off = le32(p + s + 40), len = le32(p + s + 48);
                if (off <= m) out[c++] = (Code){ i + off, min_sz(len, m - off), arch };
            }
            if (l < 8 || l > m - s) break;
            s += l;
        }
    }
    for (int k = 0; k < c; k++) if (out[k].a + out[k].len - i > *skip) *skip = out[k].a + out[k].len - i;
    return c;
}

u8 *branch_forward(Env *e, u8 *b, size_t n, int owned, Buf *side) {
    size_t end = 0;
    u64 regions = 0;
    Buf list = { NULL, 0, 0, 0, side->e };
    for (size_t i = 0; i + 256 < n;) {
        Code c[96];
        size_t skip = 0;
        int k = 0;
        if ((b[i] == 'M' && b[i + 1] == 'Z') || (b[i] == 0x7f && b[i + 1] == 'E') || (b[i] == 0xcf && b[i + 1] == 0xfa)) k = code_regions(b, n, i, c, 96, &skip);
        for (int j = 0; j < k; j++) {
            if (c[j].a < end || c[j].len < 64) continue;    /* regions must be ordered and disjoint */
            if (!owned) { /* never touch the caller's data */
                u8 *copy = sch_alloc_raw(e, n);
                memcpy(copy, b, n);
                b = copy;
                owned = 1;
            }
            arm64(b + c[j].a, c[j].len, 0);
            buf_varint(&list, c[j].a - end);
            buf_varint(&list, (u64)c[j].len << 2 | (u64)c[j].arch);
            end = c[j].a + c[j].len;
            regions++;
        }
        i += skip ? skip : 1;
    }
    if (!regions) return NULL;
    buf_varint(side, regions);
    buf_put(side, list.b, list.n);
    sch_free(side->e, list.b);
    return b;
}
void branch_inverse(Env *e, u8 *b, size_t n, const u8 *side, size_t sn) {
    Rd r = { side, sn, 0, e };
    size_t end = 0;
    for (u64 k = rd_varint(&r); k; k--) {
        const u64 gap = rd_varint(&r), v = rd_varint(&r), len = v >> 2;
        if (gap > n - end || len > n - end - gap) CORRUPT(e);
        if ((v & 3) == ARCH_X86) x86_inverse(b + end + gap, (size_t)len);
        else if ((v & 3) == ARCH_ARM64) arm64(b + end + gap, (size_t)len, 1);
        else CORRUPT(e);
        end += (size_t)(gap + len);
    }
    if (r.pos != sn) CORRUPT(e);
}

/* ---------- long repeats ----------
 * Groups are coded in parallel and cannot see each other, so long copies of earlier data are taken
 * out first. Copies the coder would find itself are better left to it, unless they are very long. */
#define DEDUP_MIN 2048u         /* smallest copy in the old layout */
#define NEAR_MIN 8192u          /* if the coder sees the source, too: it needs few bits for a copy */
#define SHORT_MIN 256u          /* if it probably does not, or in machine code and other binary data */
#define ANCHOR 32u              /* one anchor per block of this size; matches are found at any offset */
#define AHEAD 24u
#define ALIGN 4u                /* what is left must not lose its alignment */

typedef struct { u32 at, src, len; } Copy;

static int worth_anchoring(const u8 *p) { /* runs and simple patterns compress well anyway */
    u32 seen[8] = { 0 };
    int d = 0;
    for (size_t i = 0; i < ANCHOR; i++) {
        const u32 m = 1u << (p[i] & 31);
        d += !(seen[p[i] >> 5] & m);
        seen[p[i] >> 5] |= m;
    }
    return d >= 8;
}
static int is_text(const u8 *p) {
    u32 k = 0;
    for (size_t i = 0; i < ANCHOR; i++) k += (p[i] >= 32 && p[i] < 127) || p[i] == 10 || p[i] == 13 || p[i] == 9;
    return k >= ANCHOR - ANCHOR / 8;
}
/* Copies in the new layout: the number, then for each the gap, the length and the distance */
typedef struct { NumModel gap, len, dist; Prob same; } CopyModel;
static void copy_model(CopyModel *m) { num_init(&m->gap); num_init(&m->len); num_init(&m->dist); prob_init(&m->same, 1); }
static void code_copy(Rc *c, CopyModel *m, u32 *gap, u32 *len, u32 *dist, u32 last) {
    *gap = rc_num(c, &m->gap, *gap);
    *len = rc_num(c, &m->len, *len);
    if (rc_prob(c, &m->same, *dist == last)) *dist = last;
    else *dist = rc_num(c, &m->dist, *dist);
}

/* groups: how many the coder will probably form. Returns the kind of layer, 0: nothing to do */
int dedup_forward(Env *e, const u8 *b, size_t n, size_t groups, Buf *out, Buf *side, Hints *h) {
    if (n < 2 * DEDUP_MIN) return 0;
    int bits = 10, layer = LAYER_DEDUP;
    while (bits < 23 && (size_t)ANCHOR << bits < 2 * n) bits++;
    u32 *tab = sch_alloc(e, sizeof(u32) << bits);           /* block number + 1 */
    const size_t zone = groups > 1 ? n / groups + 1 : n;
    const u32 mul = 0x2F0B4C47u;
    u32 top = 1, roll = 0, ahead = 0;                       /* ahead: the same for a later position */
    for (u32 i = 1; i < ANCHOR; i++) top *= mul;
    Copy *cp = NULL;
    size_t nc = 0, cap = 0, done = 0, pos = 0;
    size_t quiet = 0;                                       /* no lookups before this position */
    int fresh = 1;
    while (pos + ANCHOR <= n) {
        if (fresh) {
            roll = ahead = 0;
            for (u32 i = 0; i < ANCHOR; i++) roll = roll * mul + b[pos + i] + 1;
            if (pos + AHEAD + ANCHOR < n) for (u32 i = 0; i < ANCHOR; i++) ahead = ahead * mul + b[pos + AHEAD + i] + 1;
            fresh = 0;
        }
        if (pos + AHEAD + ANCHOR < n) { /* only to have the table entry in the cache in time */
            PREFETCH(&tab[ahead * 0x9E3779B1u >> (32 - bits)]);
            ahead = (ahead - (b[pos + AHEAD] + 1u) * top) * mul + b[pos + AHEAD + ANCHOR] + 1;
        }
        u32 *slot = &tab[roll * 0x9E3779B1u >> (32 - bits)];
        if (*slot && pos >= quiet) {
            size_t src = (size_t)(*slot - 1) * ANCHOR, a = pos;
            const size_t dist = pos - src;                  /* source and copy must not overlap */
            if (dist >= DEDUP_MIN && !memcmp(b + src, b + pos, ANCHOR)) {
                size_t l = ANCHOR;
                while (l < dist && pos + l < n && b[src + l] == b[pos + l]) l++;
                while (l < dist && a > done && src > 0 && b[src - 1] == b[a - 1]) { a--; src--; l++; }
                l -= l % ALIGN;
                const u32 min = zone < n && (src / zone != a / zone || !is_text(b + pos)) ? SHORT_MIN : NEAR_MIN;
                /* pictures and sound lose their geometry if parts disappear */
                const Hint *x = h->n ? hint_at(h, a, a + min_sz(l, SEG)) : NULL;
                if (l >= min && (!x || l >= 4 * SEG)) {
                    if (l < DEDUP_MIN) layer = LAYER_COPIES;
                    if (nc == cap) cp = sch_grow(e, cp, (cap = cap * 2 + 64) * sizeof *cp);
                    cp[nc++] = (Copy){ (u32)a, (u32)src, (u32)l };
                    pos = done = a + l;
                    fresh = 1;
                    continue;
                }
                quiet = a + l;                              /* do not measure the same match again */
            }
        }
        if (pos % ANCHOR == 0 && worth_anchoring(b + pos)) *slot = (u32)(pos / ANCHOR) + 1;
        if (pos + ANCHOR < n) roll = (roll - (b[pos] + 1u) * top) * mul + b[pos + ANCHOR] + 1;
        pos++;
    }
    sch_free(e, tab);
    if (!nc) return 0;
    Edit *ed = sch_alloc_raw(e, nc * sizeof *ed);
    Rc *c = sch_alloc(e, sizeof *c);
    rc_start_enc(c, e);
    CopyModel m;
    copy_model(&m);
    buf_varint(side, nc);
    size_t p = 0;
    u32 last = 0;
    for (size_t i = 0; i < nc; i++) {
        const size_t a = cp[i].at, l = cp[i].len;
        u32 gap = (u32)(a - p), dist = cp[i].at - cp[i].src;
        buf_put(out, b + p, gap);
        ed[i] = (Edit){ a, l, 0 };
        if (layer == LAYER_DEDUP) { buf_varint(side, gap); buf_varint(side, l - DEDUP_MIN); buf_varint(side, dist); }
        else { u32 k = (u32)(l - SHORT_MIN) / ALIGN; code_copy(c, &m, &gap, &k, &dist, last); last = dist; }
        p = a + l;
    }
    buf_put(out, b + p, n - p);
    rc_finish(c);
    if (layer == LAYER_COPIES) buf_put(side, c->out.b, c->out.n);
    hints_remap(h, ed, nc);
    sch_free(e, c->out.b);
    sch_free(e, c);
    sch_free(e, ed);
    sch_free(e, cp);
    return layer;
}
void dedup_inverse(Env *e, const u8 *t, size_t n, const u8 *side, size_t sn, u8 *out, size_t org, int layer) {
    Rd r = { side, sn, 0, e };
    size_t o = 0, p = 0;
    u64 k = rd_varint(&r);
    Rc *c = sch_alloc(e, sizeof *c);
    CopyModel m;
    u32 last = 0;
    if (layer == LAYER_COPIES) {
        if (k > org / SHORT_MIN) CORRUPT(e);
        rc_start_dec(c, e, side + r.pos, sn - r.pos);
        copy_model(&m);
        r.pos = sn;
    }
    for (; k; k--) {
        u64 gap, len, dist;
        if (layer == LAYER_COPIES) {
            u32 g = 0, l = 0, d = 0;
            code_copy(c, &m, &g, &l, &d, last);
            last = d;
            gap = g;
            len = (u64)l * ALIGN + SHORT_MIN;
            dist = d;
        } else {
            gap = rd_varint(&r);
            len = rd_varint(&r) + DEDUP_MIN;
            dist = rd_varint(&r);
            if (len < DEDUP_MIN) CORRUPT(e);
        }
        if (gap > n - p || gap > org - o) CORRUPT(e);
        memcpy(out + o, t + p, (size_t)gap);
        o += (size_t)gap;
        p += (size_t)gap;
        if (len > org - o || dist > o || dist < len) CORRUPT(e);
        memcpy(out + o, out + o - dist, (size_t)len);
        o += (size_t)len;
    }
    if (n - p != org - o || r.pos != sn) CORRUPT(e);
    memcpy(out + o, t + p, n - p);
    sch_free(e, c);
}
