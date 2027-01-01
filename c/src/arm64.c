/* ARM64 machine code. Like split.c, this layer makes addresses absolute and moves them into streams of
 * their own: calls (BL), distant jumps (B), data (ADRP). An ADRP holds only the 4 KB page; the rest of the
 * address is in one of the next instructions and is moved along. The instructions stay where they are, with
 * the opcode as the first byte instead of the last.
 * Copyright (c) 2026 Taiizor. MIT License. */
#include "layers.h"

#define BLOCK 4096u                                 /* code is recognised, and described, in blocks */
#define WINDOW 8                                    /* so many instructions after ADRP may hold the rest */
#define NEAR_JUMP 256u                              /* shorter jumps (in instructions) are left alone */
#define PAGE 4096u
enum { CALLS, JUMPS, DATA, STREAMS };
/* what is left of an instruction whose address was moved */
#define CALL 0x94000000u
#define JUMP 0x14000000u
#define IS_ADRP(w) (((w) & 0x9f000000u) == 0x90000000u)
#define ADRP_KEPT 0x9f00001fu
#define REG_D(w) ((w) & 31)
#define REG_N(w) ((w) >> 5 & 31)

static i32 imm26(u32 w) { return (i32)(w << 6) >> 6; }
static i32 imm21(u32 w) { return (i32)(((w >> 5 & 0x7ffff) << 2 | (w >> 29 & 3)) << 11) >> 11; }
/* ADD, load or store with a 12-bit offset: how far must the offset be shifted? -1: something else */
static int offset_shift(u32 w) {
    if ((w & 0xffc00000u) == 0x91000000u) return 0;
    if ((w & 0x3b000000u) != 0x39000000u) return -1;
    const int s = (int)(w >> 30) + ((w & 0x04800000u) == 0x04800000u ? 4 : 0);
    return s > 4 ? -1 : s;
}
#define OFFSET(w) ((w) >> 10 & 4095)
#define OFFSET_BITS (4095u << 10)

/* ---------- recognising code ---------- */
#define LOOK 256                                    /* blocks per job */
/* score: percent of usual opcodes; signs: what hardly occurs in other data; phase: where instructions start, modulo 4 */
typedef struct { u8 score, signs, phase, code; } Block;
typedef struct { const u8 *b; size_t n; Block *k; u8 usual[256]; } Look;

static void look(void *ctx, int job) {
    const Look *L = ctx;
    const u8 *b = L->b;
    const size_t last = min_sz(((size_t)job + 1) * LOOK * BLOCK, L->n);
    for (size_t k = (size_t)job * LOOK; k * BLOCK < last; k++) {
        const size_t a = k * BLOCK, end = min_sz(a + BLOCK, L->n);
        u32 c[4] = { 0 }, f = 0, signs = 0;
        for (size_t i = a; i < end; i++) c[(i + 1) & 3] += L->usual[b[i]];
        for (u32 i = 1; i < 4; i++) if (c[i] > c[f]) f = i;
        for (size_t i = a + f; i < end && i + 4 <= L->n; i += 4) {
            const u32 w = le32(b + i);
            signs += w == 0xd65f03c0u || (w & 0xfe007fffu) == 0xa8007bfdu; /* RET; STP or LDP of x29 and x30 on the stack */
            if (IS_ADRP(w) && i + 8 <= L->n) {
                const u32 x = le32(b + i + 4);
                signs += REG_N(x) == REG_D(w) && offset_shift(x) >= 0;
            }
        }
        L->k[k] = (Block){ (u8)(c[f] * 400 / (u32)(end - a)), (u8)(signs > 255 ? 255 : signs), (u8)f, 0 };
    }
}
static Block *find_code(Env *e, int threads, const u8 *b, size_t n, const Hints *h, size_t blocks) {
    static const u8 usual[] = { 0x14, 0x17, 0x1e, 0x2a, 0x39, 0x3d, 0x4e, 0x52, 0x54, 0x6b, 0x6e, 0x71, 0x8b, 0x90, 0x91, 0x94,
                                0x97, 0xa9, 0xaa, 0xad, 0xb0, 0xb4, 0xb9, 0xd0, 0xd1, 0xd2, 0xd6, 0xeb, 0xf0, 0xf1, 0xf8, 0xf9 };
    Look L = { b, n, sch_alloc(e, blocks * sizeof(Block)), { 0 } };
    for (size_t i = 0; i < sizeof usual; i++) L.usual[usual[i]] = 1;
    sch_parallel(threads, (int)((blocks + LOOK - 1) / LOOK), look, &L);
    Block *k = L.k;
    for (size_t i = 0; i < blocks; i++)
        k[i].code = k[i].score >= 45 && k[i].signs >= 4 && !(h->n && hint_at(h, i * BLOCK, min_sz((i + 1) * BLOCK, n)));
    /* the edges of code, and small gaps */
#define JOINS(i, j) (k[j].code && k[i].phase == k[j].phase)
    for (size_t i = 1; i < blocks; i++) k[i].code |= k[i].score >= 30 && JOINS(i, i - 1);
    for (size_t i = blocks - 1; i-- > 0;) k[i].code |= k[i].score >= 30 && JOINS(i, i + 1);
    for (size_t i = 1; i + 1 < blocks; i++) {
        const Block *p = &k[i - 1];
        if (k[i].code || !p->code) continue;
        if ((k[i + 1].code && k[i + 1].phase == p->phase) || (i + 2 < blocks && k[i + 2].code && k[i + 2].phase == p->phase)) { k[i].code = 1; k[i].phase = p->phase; }
    }
    return k;
}
/* Where do pages begin? Two uses of the same address in different pages differ by one in ADRP. Returns the
 * position of the instruction at a in its page, minus a, in instructions. */
static u32 page_offset(Env *e, const u8 *b, size_t a, size_t end) {
    enum { N = PAGE / 4 };
    i32 *vote = sch_alloc(e, (N + 1) * sizeof *vote);
    struct { u32 at; i32 page; } *last = sch_alloc(e, 4096 * sizeof *last);
    for (size_t i = a; i + 8 <= end; i += 4) {
        const u32 w = le32(b + i), x = le32(b + i + 4);
        const int s = offset_shift(x);
        if (!IS_ADRP(w) || s < 0 || REG_N(x) != REG_D(w)) continue;
        const u32 o = OFFSET(x) << s & 4095, at = (u32)((i - a) / 4) + 1;
        const i32 page = imm21(w);
        if (last[o].at) {
            const u32 d = at - last[o].at;
            const i32 less = last[o].page - page, q = (i32)(d / N);
            if (d % N && q < 16 && (less == q || less == q + 1)) { /* a boundary in (u, v], or none there */
                const u32 u = (last[o].at - 1) % N, v = (at - 1) % N;
                const i32 y = less == q ? -1 : 1;
                vote[u + 1] += y;
                vote[v + 1] -= y;
                if (u > v) vote[0] += y;
            }
        }
        last[o].at = at;
        last[o].page = page;
    }
    i32 sum = 0, most = 0;
    u32 best = 0;
    for (u32 i = 0; i < N; i++) { sum += vote[i]; if (sum > most) { most = sum; best = i; } }
    sch_free(e, vote);
    sch_free(e, last);
    return (N - best) % N;
}

/* ---------- the layer ---------- */
/* Side information: number of regions; for each the gap before it in blocks, its length in blocks * 4 + phase,
 * page_offset; the number of addresses in each stream; then, coded, whether an address was moved, wherever
 * an instruction looks like it. */
typedef struct { u32 rest; size_t until; } Wait;        /* the rest of an address, and how long to look for its place */

int arm64_forward(Env *e, int threads, const u8 *b, size_t n, Buf *out, Buf *side, Hints *h) {
    const size_t blocks = (n + BLOCK - 1) / BLOCK;
    if (n < BLOCK) return 0;
    Block *kind = find_code(e, threads, b, n, h, blocks);
    size_t code = 0;
    for (size_t k = 0; k < blocks; k++) code += kind[k].code;
    if (!code) { sch_free(e, kind); return 0; }
    Rc *c = sch_alloc(e, sizeof *c);
    rc_start_enc(c, e);
    Prob flag[STREAMS];
    prob_init(flag, STREAMS);
    Buf adr[STREAMS], list = { NULL, 0, 0, 0, e };
    for (int s = 0; s < STREAMS; s++) adr[s] = (Buf){ NULL, 0, 0, 0, e };
    u64 regions = 0;
    size_t done = 0;
    buf_put(out, b, n);
    Hints found = { NULL, 0, 0 };
    for (size_t k = 0; k < blocks;) {
        if (!kind[k].code) { k++; continue; }
        const size_t first = k;
        const u32 phase = kind[k].phase;
        while (k < blocks && kind[k].code && kind[k].phase == phase) k++;
        const size_t a = first * BLOCK + phase, end = min_sz(k * BLOCK, n);
        const u32 page = page_offset(e, b, a, end);
        Wait wait[32] = { { 0, 0 } };
        u8 *t = out->b;
        for (size_t i = a; i + 4 <= end; i += 4) {
            u32 w = le32(b + i);
            const u32 pc = (u32)((i - a) / 4) + page + (u32)(a / PAGE) * (PAGE / 4); /* in instructions */
            u8 v[4];
            if (w >> 26 == CALL >> 26) {
                if (rc_prob(c, &flag[CALLS], w != CALL)) { wr_be32(v, pc + (u32)imm26(w)); buf_put(&adr[CALLS], v, 4); w = CALL; }
            } else if (w >> 26 == JUMP >> 26) {
                if (w == JUMP) rc_prob(c, &flag[JUMPS], 0);
                else if ((u32)imm26(w) + NEAR_JUMP > 2 * NEAR_JUMP) { rc_prob(c, &flag[JUMPS], 1); wr_be32(v, pc + (u32)imm26(w)); buf_put(&adr[JUMPS], v, 4); w = JUMP; }
            } else if (IS_ADRP(w)) {
                const u32 r = REG_D(w), to = pc / (PAGE / 4) + (u32)imm21(w);
                u32 rest = 0;
                wait[r].until = 0;
                if (!(w & ~ADRP_KEPT)) rc_prob(c, &flag[DATA], 0);
                else if (to < 1u << 20) { /* within the 4 GB that the stream can express */
                    rc_prob(c, &flag[DATA], 1);
                    for (size_t j = i + 4; j <= i + 4 * WINDOW && j + 4 <= end; j += 4) {
                        const u32 x = le32(b + j);
                        const int s = offset_shift(x);
                        if (IS_ADRP(x) && REG_D(x) == r) break;
                        if (s < 0 || REG_N(x) != r) continue;
                        if (OFFSET(x) << s < PAGE) { rest = OFFSET(x) << s; wait[r].until = j; }
                        break;
                    }
                    wr_be32(v, to * PAGE | rest);
                    buf_put(&adr[DATA], v, 4);
                    w &= ADRP_KEPT;
                }
            } else if (i && wait[REG_N(w)].until == i) w &= ~OFFSET_BITS;
            wr_be32(t + i, w);
        }
        buf_varint(&list, first - (done + BLOCK - 1) / BLOCK);
        buf_varint(&list, (u64)(k - first) << 2 | phase);
        buf_varint(&list, page);
        hint_add(e, &found, a, end, SEG_GEN, PAR_ARM64 | phase);
        done = end;
        regions++;
    }
    sch_free(e, kind);
    rc_finish(c);
    const int worth = adr[CALLS].n + adr[JUMPS].n + adr[DATA].n >= 4 * 64;
    if (worth) {
        for (size_t i = 0; i < (0 - n) % 4; i++) buf_u8(out, 0); /* keep the addresses aligned */
        buf_varint(side, regions);
        buf_put(side, list.b, list.n);
        for (int s = 0; s < STREAMS; s++) { buf_varint(side, adr[s].n / 4); buf_put(out, adr[s].b, adr[s].n); }
        buf_put(side, c->out.b, c->out.n);
        for (size_t i = 0; i < found.n; i++) hint_add(e, h, found.h[i].a, found.h[i].end, found.h[i].kind, found.h[i].par);
        hints_sort(h);
    } else { sch_free(e, out->b); memset(out, 0, sizeof *out); }
    for (int s = 0; s < STREAMS; s++) sch_free(e, adr[s].b);
    sch_free(e, found.h);
    sch_free(e, list.b);
    sch_free(e, c->out.b);
    sch_free(e, c);
    return worth;
}
void arm64_inverse(Env *e, const u8 *t, size_t n, const u8 *side, size_t sn, u8 *out, size_t org) {
    Rd r = { side, sn, 0, e };
    const u64 regions = rd_varint(&r);
    const size_t list = r.pos;
    if (regions > org / BLOCK + 1) CORRUPT(e);
    for (u64 k = 0; k < 3 * regions; k++) rd_varint(&r); /* first to what comes after the list */
    const size_t pad = (org + 3) & ~(size_t)3;
    if (n < pad || (n - pad) % 4) CORRUPT(e);
    const u8 *adr[STREAMS], *stop[STREAMS], *at = t + pad;
    for (int s = 0; s < STREAMS; s++) {
        const u64 k = rd_varint(&r);
        if (k > (u64)(t + n - at) / 4) CORRUPT(e);
        adr[s] = at;
        stop[s] = at += 4 * (size_t)k;
    }
    if (at != t + n) CORRUPT(e);
    Rc *c = sch_alloc(e, sizeof *c);
    rc_start_dec(c, e, side + r.pos, sn - r.pos);
    Prob flag[STREAMS];
    prob_init(flag, STREAMS);
    r.pos = list;
    memcpy(out, t, org);
#define NEXT(s) (adr[s] == stop[s] ? (CORRUPT(e), 0u) : (adr[s] += 4, be32(adr[s] - 4)))
    size_t done = 0;
    for (u64 k = 0; k < regions; k++) {
        const u64 gap = rd_varint(&r), v = rd_varint(&r), page = rd_varint(&r), first = (done + BLOCK - 1) / BLOCK;
        if (gap > org / BLOCK || v >> 2 > org / BLOCK + 1 || (first + gap) * BLOCK > org || page >= PAGE / 4) CORRUPT(e);
        const size_t a = (size_t)(first + gap) * BLOCK + (size_t)(v & 3), end = min_sz((size_t)(first + gap + (v >> 2)) * BLOCK, org);
        Wait wait[32] = { { 0, 0 } };
        for (size_t i = a; i + 4 <= end; i += 4) {
            u32 w = be32(t + i);
            const u32 pc = (u32)((i - a) / 4) + (u32)page + (u32)(a / PAGE) * (PAGE / 4);
            if (w == CALL) { if (rc_prob(c, &flag[CALLS], 0)) w |= (NEXT(CALLS) - pc) & 0x3ffffff; }
            else if (w == JUMP) { if (rc_prob(c, &flag[JUMPS], 0)) w |= (NEXT(JUMPS) - pc) & 0x3ffffff; }
            else if (IS_ADRP(w)) {
                wait[REG_D(w)].until = 0;
                if (!(w & ~ADRP_KEPT) && rc_prob(c, &flag[DATA], 0)) {
                    const u32 x = NEXT(DATA), d = x / PAGE - pc / (PAGE / 4);
                    wait[REG_D(w)] = (Wait){ x % PAGE, i + 4 * WINDOW };
                    w |= (d & 3) << 29 | (d >> 2 & 0x7ffff) << 5;
                }
            } else if (wait[REG_N(w)].until && wait[REG_N(w)].until >= i) {
                const int s = offset_shift(w);
                if (s >= 0) { if (!OFFSET(w)) w |= wait[REG_N(w)].rest >> s << 10; wait[REG_N(w)].until = 0; }
            }
            out[i] = (u8)w;
            out[i + 1] = (u8)(w >> 8);
            out[i + 2] = (u8)(w >> 16);
            out[i + 3] = (u8)(w >> 24);
        }
        done = end;
    }
#undef NEXT
    for (int s = 0; s < STREAMS; s++) if (adr[s] != stop[s]) CORRUPT(e);
    sch_free(e, c);
}
