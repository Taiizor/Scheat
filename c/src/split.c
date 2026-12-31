/* x86 machine code. Calls, jumps and (in 64-bit code) data accesses contain an address relative to
 * the instruction, so the same target looks different everywhere it is used. This layer makes these
 * addresses absolute and moves them out of the code into three streams: calls, jumps, data. The code
 * without them repeats far better, and so do the addresses among themselves.
 * Copyright (c) 2026 Taiizor. MIT License. */
#include "layers.h"

#define BLOCK 4096u                                 /* code is recognised, and described, in blocks */
#define REACH (1u << 27)                            /* addresses further away than this are not touched */
enum { CALLS, JUMPS, DATA, STREAMS };
#define CONTEXTS (258 + 256)

/* Opcodes that are often followed by a ModRM byte and an address. 1: one-byte opcodes, 2: after 0x0f */
static void opcodes(u8 op[256]) {
    static const u8 one[] = { 0x03, 0x0b, 0x23, 0x2b, 0x33, 0x38, 0x39, 0x3a, 0x3b, 0x63, 0x80, 0x81, 0x83, 0x85, 0x88, 0x89,
                              0x8a, 0x8b, 0x8d, 0xc6, 0xc7, 0xf6, 0xff };
    static const u8 two[] = { 0x10, 0x11, 0x12, 0x16, 0x28, 0x29, 0x2e, 0x2f, 0x54, 0x57, 0x58, 0x59, 0x5c, 0x5e, 0x6e, 0x6f,
                              0x7f, 0xaf, 0xb1, 0xb6, 0xb7, 0xbe, 0xbf, 0xc1, 0xef };
    memset(op, 0, 256);
    for (size_t i = 0; i < sizeof one; i++) op[one[i]] |= 1;
    for (size_t i = 0; i < sizeof two; i++) op[two[i]] |= 2;
}
/* May an address follow the byte x, which comes after q and p? Returns its stream or -1 */
static int follows(const u8 op[256], unsigned q, unsigned p, unsigned x, int x64, int *ctx) {
    if (x == 0xe8) { *ctx = (int)p; return CALLS; }
    if (x == 0xe9) { *ctx = 256; return JUMPS; }
    if (p == 0x0f && (x & 0xf0) == 0x80) { *ctx = 257; return JUMPS; }
    if (x64 && (x & 0xc7) == 5 && (op[p] & (q == 0x0f ? 3 : 1))) { *ctx = 258 + (int)p; return DATA; } /* RIP-relative */
    return -1;
}
static int plausible(u32 r) { return r && r != 0xfffffffcu && r + REACH < 2 * REACH; } /* 0, -4: left to the linker */

/* ---------- recognising code ---------- */
#define NEAR(p) ((u8)((p) + 1) < 2)                 /* top byte of a short distance, either way */
typedef struct { const u8 *b; size_t n; u8 *good, *kind; } Look; /* kind: 1 code, 2 much 64-bit code */
#define LOOK 256u                                   /* blocks per job */

static void look(void *ctx, int job) {
    const Look *L = ctx;
    const u8 *b = L->b;
    const size_t end = min_sz(((size_t)job + 1) * LOOK * BLOCK, L->n);
    for (size_t k = (size_t)job * LOOK; k * BLOCK < end; k++) {
        const size_t stop = min_sz((k + 1) * BLOCK, L->n < 8 ? 0 : L->n - 7);
        u32 at[4] = { 0 }, all = 0, wide = 0;   /* at: short distances by position */
        for (size_t i = k * BLOCK; i < stop; i++) {
            const u8 x = b[i], y = b[i + 1];
            int d;                              /* where the top byte of the distance is */
            if ((x & 254) == 0xe8) d = 4;
            else if ((x == 0x0f && (y & 0xf0) == 0x80) || (x == 0xff && y == 0x15)) d = 5;
            else if ((x & 0xf8) == 0x48 && (y == 0x8b || y == 0x8d || y == 0x89)) {
                wide++;
                if ((b[i + 2] & 0xc7) != 5) continue;
                d = 6;
            }
            else continue;
            all++;
            at[i & 3] += NEAR(b[i + d]);
        }
        const u32 good = at[0] + at[1] + at[2] + at[3];
        /* most of them at the same position modulo 4: numbers, or code of another processor */
        int uneven = 0;
        for (int i = 0; i < 4; i++) uneven |= at[i] * 2 > good;
        L->good[k] = (u8)(good > 255 ? 255 : good);
        L->kind[k] = (u8)((good >= 10 && good * 3 >= all && !uneven) | (wide >= 24) << 1);
    }
}
/* Marks the blocks that contain code. Returns kind[]: bit 0: code, bit 1: 64-bit */
static u8 *find_code(Env *e, int threads, const u8 *b, size_t n, const Hints *h, size_t blocks) {
    Look L = { b, n, sch_alloc(e, blocks), sch_alloc(e, blocks) };
    sch_parallel(threads, (int)((blocks + LOOK - 1) / LOOK), look, &L);
    u8 *k = L.kind;
    for (size_t i = 0; i < blocks; i++) if (k[i] & 1 && h->n && hint_at(h, i * BLOCK, min_sz((i + 1) * BLOCK, n))) k[i] &= 2;
    /* the edges of code, and small gaps */
    for (size_t i = 1; i < blocks; i++) if (k[i - 1] & 1 && L.good[i] >= 4) k[i] |= 1;
    for (size_t i = blocks - 1; i-- > 0;) if (k[i + 1] & 1 && L.good[i] >= 4) k[i] |= 1;
    for (size_t i = 1; i + 1 < blocks; i++) if (k[i - 1] & 1 && (k[i + 1] & 1 || (i + 2 < blocks && k[i + 2] & 1))) k[i] |= 1;
    sch_free(e, L.good);
    return k;
}

/* ---------- the layer ---------- */
/* Side information: number of regions; for each the gap before it and its length * 2 + 64-bit, in blocks;
 * the number of addresses in each stream; then, coded, whether an address was moved, wherever one may follow. */
int split_forward(Env *e, int threads, const u8 *b, size_t n, Buf *out, Buf *side, Hints *h) {
    const size_t blocks = (n + BLOCK - 1) / BLOCK;
    if (n < BLOCK) return 0;
    u8 op[256], *kind = find_code(e, threads, b, n, h, blocks);
    opcodes(op);
    Rc *c = sch_alloc(e, sizeof *c);
    rc_start_enc(c, e);
    Prob *flag = sch_alloc(e, CONTEXTS * sizeof *flag);
    prob_init(flag, CONTEXTS);
    Buf adr[STREAMS], list = { NULL, 0, 0, 0, e };
    for (int s = 0; s < STREAMS; s++) adr[s] = (Buf){ NULL, 0, 0, 0, e };
    Edit *ed = NULL;
    size_t ne = 0, cap = 0, done = 0, o = 0;
    buf_need(out, n + STREAMS + 1);
    u8 *t = out->b;
    for (size_t k = 0; k < blocks;) {
        if (!(kind[k] & 1)) { k++; continue; }
        const size_t first = k;
        size_t wide = 0;
        for (; k < blocks && kind[k] & 1; k++) wide += kind[k] >> 1;
        const int x64 = wide * 4 > k - first;
        const size_t a = first * BLOCK, end = min_sz(k * BLOCK, n);
        memcpy(t + o, b + done, a - done);
        o += a - done;
        const size_t before = o;
        unsigned q = a > 1 ? b[a - 2] : 0, p = a ? b[a - 1] : 0;
        for (size_t i = a; i < end;) {
            const unsigned x = b[i++];
            t[o++] = (u8)x;
            int ctx, s;
            if (end - i >= 4 && (s = follows(op, q, p, x, x64, &ctx)) >= 0) {
                const u32 r = le32(b + i);
                if (rc_prob(c, &flag[ctx], plausible(r))) {
                    u8 v[4];
                    i += 4;
                    wr_be32(v, r + (u32)i);
                    buf_put(&adr[s], v, 4);
                    q = b[i - 2];
                    p = b[i - 1];
                    continue;
                }
            }
            q = p;
            p = x;
        }
        buf_varint(&list, first - (done + BLOCK - 1) / BLOCK);
        buf_varint(&list, (u64)(k - first) << 1 | (u64)x64);
        if (ne == cap) ed = sch_grow(e, ed, (cap = cap * 2 + 64) * sizeof *ed);
        ed[ne++] = (Edit){ a, end - a, o - before };
        done = end;
    }
    sch_free(e, kind);
    sch_free(e, flag);
    rc_finish(c);
    const int worth = adr[CALLS].n + adr[JUMPS].n + adr[DATA].n >= 4 * 64;
    if (worth) {
        memcpy(t + o, b + done, n - done);
        o += n - done;
        while (o & 3) t[o++] = 0;                   /* keep the addresses aligned */
        buf_varint(side, ne);
        buf_put(side, list.b, list.n);
        for (int s = 0; s < STREAMS; s++) {
            buf_varint(side, adr[s].n / 4);
            if (adr[s].n) memcpy(t + o, adr[s].b, adr[s].n);
            o += adr[s].n;
        }
        buf_put(side, c->out.b, c->out.n);
        out->n = o;
        hints_remap(h, ed, ne);
    } else { sch_free(e, out->b); memset(out, 0, sizeof *out); }
    for (int s = 0; s < STREAMS; s++) sch_free(e, adr[s].b);
    sch_free(e, list.b);
    sch_free(e, ed);
    sch_free(e, c->out.b);
    sch_free(e, c);
    return worth;
}
void split_inverse(Env *e, const u8 *t, size_t n, const u8 *side, size_t sn, u8 *out, size_t org) {
    Rd r = { side, sn, 0, e };
    const u64 regions = rd_varint(&r);
    const size_t list = r.pos;
    if (regions > org / BLOCK + 1) CORRUPT(e);
    for (u64 k = 0; k < 2 * regions; k++) rd_varint(&r); /* first to what comes after the list */
    const u8 *adr[STREAMS], *stop[STREAMS];
    u64 sum = 0;
    for (int s = 0; s < STREAMS; s++) {
        const u64 k = rd_varint(&r);
        if (k > org / 4 - sum) CORRUPT(e);
        adr[s] = t + 4 * (size_t)sum;                /* for now: without the code in front */
        sum += k;
    }
    const size_t rest = org - 4 * (size_t)sum, code = (rest + 3) & ~(size_t)3; /* all but the addresses; padded */
    if (n != code + 4 * (size_t)sum) CORRUPT(e);
    for (int s = 0; s < STREAMS; s++) { adr[s] += code; stop[s] = t + n; }
    for (int s = 0; s + 1 < STREAMS; s++) stop[s] = adr[s + 1];
    u8 op[256];
    opcodes(op);
    Rc *c = sch_alloc(e, sizeof *c);
    rc_start_dec(c, e, side + r.pos, sn - r.pos);
    Prob *flag = sch_alloc(e, CONTEXTS * sizeof *flag);
    prob_init(flag, CONTEXTS);
    r.pos = list;
    size_t i = 0, o = 0;                            /* i: in t */
    for (u64 k = 0; k <= regions; k++) {
        size_t a = org, end = org;
        int x64 = 0;
        if (k < regions) {
            const u64 gap = rd_varint(&r), v = rd_varint(&r), at = (o + BLOCK - 1) / BLOCK;
            if (gap > org / BLOCK || v >> 1 > org / BLOCK + 1 || (at + gap) * BLOCK > org) CORRUPT(e);
            a = (size_t)(at + gap) * BLOCK;
            end = min_sz(a + (size_t)(v >> 1) * BLOCK, org);
            x64 = (int)(v & 1);
        }
        if (a - o > rest - i) CORRUPT(e);
        memcpy(out + o, t + i, a - o);
        i += a - o;
        o = a;
        unsigned q = o > 1 ? out[o - 2] : 0, p = o ? out[o - 1] : 0;
        while (o < end) {
            if (i == rest) CORRUPT(e);
            const unsigned x = t[i++];
            out[o++] = (u8)x;
            int ctx, s;
            if (end - o >= 4 && (s = follows(op, q, p, x, x64, &ctx)) >= 0 && rc_prob(c, &flag[ctx], 0)) {
                if (adr[s] == stop[s]) CORRUPT(e);
                const u32 v = be32(adr[s]) - (u32)(o + 4);
                adr[s] += 4;
                for (int j = 0; j < 4; j++) out[o++] = (u8)(v >> (8 * j));
                q = out[o - 2];
                p = out[o - 1];
                continue;
            }
            q = p;
            p = x;
        }
    }
    for (int s = 0; s < STREAMS; s++) if (adr[s] != stop[s]) CORRUPT(e);
    if (i != rest) CORRUPT(e);
    sch_free(e, flag);
    sch_free(e, c);
}
