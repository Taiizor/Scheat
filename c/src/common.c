/* Memory, buffers, checksums, tables, arithmetic coder.
 * Copyright (c) 2026 Taiizor. MIT License. */
#if defined(__linux__) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE /* madvise and MADV_HUGEPAGE, which -std=c11 hides */
#endif
#include "common.h"
#include "mix.h"
#if defined(__linux__)
#include <sys/mman.h>
#endif

/* ---------- memory ---------- */
typedef struct { MemNode node; void *raw; } MemHdr;
#define HDR(p) ((MemHdr *)(void *)((u8 *)(p) - 64))

void sch_fail(Env *e, int err) {
    e->err = err;
    longjmp(e->jb, 1);
}
void sch_env_init(Env *e) {
    e->err = 0;
    e->child = NULL;
    e->mem.next = e->mem.prev = &e->mem;
    e->mem.size = 0;
}
static void *mem_new(size_t n, int zero) {
    if (n > SIZE_MAX - 192) return NULL;
    void *raw = zero ? calloc(1, n + 128) : malloc(n + 128);
    if (!raw) return NULL;
    u8 *p = (u8 *)(((uintptr_t)raw + 127) & ~(uintptr_t)63);
    HDR(p)->raw = raw;
    HDR(p)->node.size = n;
#if defined(__linux__) && defined(MADV_HUGEPAGE)
    if (n >= (4u << 20)) { /* model tables are accessed randomly: large pages help a lot */
        uintptr_t a = ((uintptr_t)p + (2u << 20) - 1) & ~(uintptr_t)((2u << 20) - 1);
        uintptr_t z = ((uintptr_t)p + n) & ~(uintptr_t)((2u << 20) - 1);
        if (z > a) (void)madvise((void *)a, z - a, MADV_HUGEPAGE);
    }
#endif
    return p;
}
void sch_adopt(Env *e, void *p) {
    if (!p) return;
    MemNode *m = &HDR(p)->node;
    m->next = e->mem.next;
    m->prev = &e->mem;
    e->mem.next->prev = m;
    e->mem.next = m;
}
void *sch_detach(Env *e, void *p) {
    (void)e;
    if (!p) return NULL;
    MemNode *m = &HDR(p)->node;
    m->prev->next = m->next;
    m->next->prev = m->prev;
    return p;
}
void sch_free_detached(void *p) { if (p) free(HDR(p)->raw); }
void *sch_resize_detached(void *p, size_t used, size_t n) { /* keeps `used` bytes; NULL (p untouched): out of memory */
    void *q = mem_new(n, 0);
    if (!q) return NULL;
    if (used) memcpy(q, p, used);
    sch_free_detached(p);
    return q;
}
void sch_free(Env *e, void *p) { sch_free_detached(sch_detach(e, p)); }
Env *sch_env_child(Env *e) {
    Env *c = sch_alloc(e, sizeof *c);
    sch_env_init(c);
    return e->child = c;
}
void sch_env_child_free(Env *e) {
    if (!e->child) return;
    Env *c = e->child;
    e->child = NULL;
    sch_env_free(c);
    sch_free(e, c);
}
void sch_env_free(Env *e) {
    if (e->child) { Env *c = e->child; e->child = NULL; sch_env_free(c); }
    while (e->mem.next != &e->mem) sch_free(e, (u8 *)e->mem.next + 64);
}
void *sch_alloc(Env *e, size_t n) {
    void *p = mem_new(n, 1);
    if (!p) sch_fail(e, SCHEAT_ERROR_MEMORY);
    sch_adopt(e, p);
    return p;
}
void *sch_alloc_raw(Env *e, size_t n) {
    void *p = mem_new(n, 0);
    if (!p) sch_fail(e, SCHEAT_ERROR_MEMORY);
    sch_adopt(e, p);
    return p;
}
void *sch_grow(Env *e, void *p, size_t n) {
    void *q = sch_alloc_raw(e, n);
    if (p) {
        memcpy(q, p, min_sz(n, HDR(p)->node.size));
        sch_free(e, p);
    }
    return q;
}

/* ---------- buffers ---------- */
void buf_need(Buf *b, size_t extra) {
    if (b->cap - b->n >= extra) return;
    if (b->max && extra > b->max - b->n) CORRUPT(b->e);
    size_t c = b->cap ? b->cap * 2 : 256;
    if (c < b->n + extra) c = b->n + extra;
    if (b->max && c > b->max) c = b->max;
    b->b = sch_grow(b->e, b->b, c);
    b->cap = c;
}
void buf_spread(Buf *b, size_t from, size_t piece, size_t before, size_t after) {
    const size_t n = b->n - from, k = n / piece + (n % piece != 0), add = before + after;
    if (k > SIZE_MAX / 2 / add) CORRUPT(b->e);
    buf_need(b, k * add);
    for (size_t i = k; i-- > 0;) memmove(b->b + from + i * (piece + add) + before, b->b + from + i * piece, min_sz(piece, n - i * piece));
    b->n += k * add;
}
void buf_put(Buf *b, const void *p, size_t n) {
    if (!n) return;
    buf_need(b, n);
    memcpy(b->b + b->n, p, n);
    b->n += n;
}
void buf_varint(Buf *b, u64 v) {
    while (v >= 128) { buf_u8(b, (unsigned)(v & 127) | 128); v >>= 7; }
    buf_u8(b, (unsigned)v);
}
void buf_le32(Buf *b, u32 v) { for (int i = 0; i < 4; i++) buf_u8(b, v >> (8 * i) & 255); }
void buf_le64(Buf *b, u64 v) { for (int i = 0; i < 8; i++) buf_u8(b, (unsigned)(v >> (8 * i)) & 255); }

const u8 *rd_bytes(Rd *r, size_t n) {
    if (n > r->n - r->pos) CORRUPT(r->e);
    const u8 *p = r->b + r->pos;
    r->pos += n;
    return p;
}
unsigned rd_u8(Rd *r) { return *rd_bytes(r, 1); }
u32 rd_le32(Rd *r) { return le32(rd_bytes(r, 4)); }
u64 rd_le64(Rd *r) { u64 a = rd_le32(r); return a | (u64)rd_le32(r) << 32; }
u64 rd_varint(Rd *r) {
    u64 v = 0;
    for (int s = 0; s < 64; s += 7) {
        unsigned b = rd_u8(r);
        if (s == 63 && b > 1) break;
        v |= (u64)(b & 127) << s;
        if (b < 128) return v;
    }
    CORRUPT(r->e);
}

/* ---------- checksums ---------- */
static u32 crc_tab[8][256];
static void crc_init(void) {
    for (u32 i = 0; i < 256; i++) {
        u32 v = i;
        for (int k = 0; k < 8; k++) v = v & 1 ? v >> 1 ^ 0xEDB88320u : v >> 1;
        crc_tab[0][i] = v;
    }
    for (int t = 1; t < 8; t++)
        for (u32 i = 0; i < 256; i++) crc_tab[t][i] = crc_tab[t - 1][i] >> 8 ^ crc_tab[0][crc_tab[t - 1][i] & 255];
}
u32 sch_crc32(const u8 *b, size_t n) {
    u32 c = ~0u;
    for (; n >= 8; n -= 8, b += 8) {
        u32 x = c ^ le32(b), y = le32(b + 4);
        c = crc_tab[7][x & 255] ^ crc_tab[6][x >> 8 & 255] ^ crc_tab[5][x >> 16 & 255] ^ crc_tab[4][x >> 24] ^
            crc_tab[3][y & 255] ^ crc_tab[2][y >> 8 & 255] ^ crc_tab[1][y >> 16 & 255] ^ crc_tab[0][y >> 24];
    }
    while (n--) c = c >> 8 ^ crc_tab[0][(c ^ *b++) & 255];
    return ~c;
}
u32 sch_adler32(const u8 *b, size_t n) {
    u32 a = 1, s = 0;
    for (size_t i = 0; i < n;) {
        size_t e = min_sz(i + 5552, n);
        for (; i < e; i++) { a += b[i]; s += a; }
        a %= 65521;
        s %= 65521;
    }
    return s << 16 | a;
}
#define P1 0x9E3779B185EBCA87ull
#define P2 0xC2B2AE3D27D4EB4Full
#define P3 0x165667B19E3779F9ull
#define P4 0x85EBCA77C2B2AE63ull
#define P5 0x27D4EB2F165667C5ull
static u64 rotl(u64 v, int r) { return v << r | v >> (64 - r); }
static u64 le64(const u8 *b) { return le32(b) | (u64)le32(b + 4) << 32; }
static u64 xx_round(u64 a, u64 v) { return rotl(a + v * P2, 31) * P1; }
u64 sch_xxh64(const u8 *b, size_t n, u64 seed) {
    const u8 *end = b + n;
    u64 h;
    if (n >= 32) {
        u64 v[4] = { seed + P1 + P2, seed + P2, seed, seed - P1 };
        for (; end - b >= 32; b += 32) for (int i = 0; i < 4; i++) v[i] = xx_round(v[i], le64(b + 8 * i));
        h = rotl(v[0], 1) + rotl(v[1], 7) + rotl(v[2], 12) + rotl(v[3], 18);
        for (int i = 0; i < 4; i++) h = (h ^ xx_round(0, v[i])) * P1 + P4;
    } else h = seed + P5;
    h += n;
    for (; end - b >= 8; b += 8) h = rotl(h ^ xx_round(0, le64(b)), 27) * P1 + P4;
    if (end - b >= 4) { h = rotl(h ^ le32(b) * P1, 23) * P2 + P3; b += 4; }
    for (; b < end; b++) h = rotl(h ^ *b * P5, 11) * P1;
    h = (h ^ h >> 33) * P2;
    h = (h ^ h >> 29) * P3;
    return h ^ h >> 32;
}

/* ---------- numeric tables ----------
 * exp and ln are built from + - * / only, so that every platform and every
 * port computes the same table entries. */
i16 sch_stretch[4098];
u16 sch_squash[3076];
u32 sch_cost[4096];

static double det_exp(double x) {
    double y = x / 1024, r = 1;
    for (int k = 12; k > 0; k--) r = 1 + r * y / k;
    for (int k = 0; k < 10; k++) r *= r;
    return r;
}
static double det_ln(double y) { /* Halley's method; |ln y| <= 10 converges well within 12 steps */
    double z = 0;
    for (int k = 0; k < 12; k++) { double e = det_exp(z); z += 2 * (y - e) / (y + e); }
    return z;
}
static int round_d(double v) { return v < 0 ? -(int)(0.5 - v) : (int)(v + 0.5); }
static void tables_build(void) {
    double ln2 = det_ln(2.0);
    for (int i = 0; i < 4096; i++) {
        double p = (i + 0.5) / 4096;
        sch_stretch[i] = (i16)round_d(det_ln(p / (1 - p)) * 256);
        sch_cost[i] = (u32)round_d(-det_ln(p) / ln2 * 65536);
    }
    for (int i = 0; i < 3074; i++) {
        int v = round_d(65536 / (1 + det_exp(-(i - 1536) / 128.0)));
        sch_squash[i] = (u16)(v > 65535 ? 65535 : v);
    }
    crc_init();
    mix_tables();
}
void sch_tables_init(void) { sch_once(tables_build); }

/* ---------- arithmetic coder ---------- */
void rc_start_enc(Rc *c, Env *e) {
    memset(c, 0, sizeof *c);
    c->mode = RC_ENC;
    c->range = ~0ull;
    c->e = e;
    c->out.e = e;
}
void rc_start_dry(Rc *c) {
    memset(c, 0, sizeof *c);
    c->mode = RC_DRY;
}
u32 rc_next32(Rc *c) {
    u32 v = 0;
    for (int i = 0; i < 4; i++) {
        v <<= 8;
        if (c->ipos < c->in_n) v |= c->in[c->ipos];
        else if (c->ipos >= c->in_n + 8) CORRUPT(c->e); /* the encoder drops at most 4 zero bytes */
        c->ipos++;
    }
    return v;
}
void rc_start_dec(Rc *c, Env *e, const u8 *in, size_t n) {
    memset(c, 0, sizeof *c);
    c->mode = RC_DEC;
    c->range = ~0ull;
    c->e = e;
    c->in = in;
    c->in_n = n;
    c->code = (u64)rc_next32(c) << 32;
    c->code |= rc_next32(c);
}
void rc_carry(Rc *c) {
    size_t i = c->out.n;
    while (i > 0 && ++c->out.b[--i] == 0) {}
}
void rc_flush32(Rc *c) {
    wr_be32((buf_need(&c->out, 4), c->out.b + c->out.n), (u32)(c->low >> 32));
    c->out.n += 4;
    c->low <<= 32;
    c->range <<= 32;
}
void rc_finish(Rc *c) {
    if (c->mode != RC_ENC) return;
    u64 v = c->low + 0xffffffffu; /* any value in [low, low + range) will do */
    if (v < c->low) rc_carry(c);
    for (int s = 56; s >= 32; s -= 8) buf_u8(&c->out, (unsigned)(v >> s) & 255);
    for (int k = 0; k < 4 && c->out.n && !c->out.b[c->out.n - 1]; k++) c->out.n--;
}
u32 rc_bits(Rc *c, int n, u32 v) {
    u32 r = 0;
    for (int i = n - 1; i >= 0; i--) r = r << 1 | (u32)rc_bit(c, 32768, (int)(v >> i & 1));
    return r;
}
void prob_init(Prob *p, size_t n) {
    for (size_t i = 0; i < n; i++) p[i].fast = p[i].slow = 32768;
}
int rc_tree(Rc *c, Prob *p, int nbits, int v) {
    int r = 1;
    for (int b = nbits - 1; b >= 0; b--) r = r * 2 + rc_prob(c, &p[r], v >> b & 1);
    return r - (1 << nbits);
}
void num_init(NumModel *m) { prob_init(m->len, 40); prob_init(m->top, 40); }
u32 rc_num(Rc *c, NumModel *m, u32 v) { /* v < 2^32 - 1 */
    u32 u = v + 1, r = 1;
    int n = ilog2_u32(u), i = 0;
    while (i < 31 && rc_prob(c, &m->len[i], n > i)) i++;
    for (int j = i - 1; j >= 0; j--) {
        int b = (int)(u >> j & 1);
        b = j == i - 1 ? rc_prob(c, &m->top[i], b) : rc_bit(c, 32768, b);
        r = r * 2 + (u32)b;
    }
    return r - 1;
}
