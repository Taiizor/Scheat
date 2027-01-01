/* Frames: transformations, segments, parallel jobs, header, public API.
 * The format is described in docs/FORMAT.md.
 * Copyright (c) 2026 Taiizor. MIT License. */
#include "analyse.h"
#include "bwt.h"
#include "layers.h"
#include "lz.h"
#include "mix.h"
#include "sampled.h"

#define FORMAT_VERSION 1u
#define F_ARCHIVE 1u
#define F_STORED 2u
#define F_LAYERS 4u                             /* has layers that versions before 1.2 do not know */
#define F_CODE 8u                               /* has layer 6 or segments of machine code: since 1.3 */
#define F_TEXT 16u                              /* has sorted text, or a model that skips: since 1.5 */
#if defined(FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION)
#define T_MAX ((u64)1 << 21)                    /* small inputs that expand a lot are only slow, not interesting */
#define GROUP(L) ((L)->group > (512u * SEG) ? (L)->group >> 8 : 2 * SEG) /* several groups in small inputs, too; never less than a segment */
#else
#define T_MAX ((u64)1 << 31)                    /* transformed data of one frame */
#define GROUP(L) ((L)->group)
#endif
#define SIG_GROUP (1u << 20)
#define MAX_GROUPS 256u
#define MAX_LAYERS 8
#define TAB_BITS_MAX 22
#define MEMORY_MAX 65536u                       /* MiB; far more than any valid frame needs */
enum { CODEC_LZ, CODEC_LITE, CODEC_FULL, CODEC_MAX, CODEC_SKIP };     /* the last one is added to the three before it */

static u64 min_u64(u64 a, u64 b) { return a < b ? a : b; }
static u64 max_u64(u64 a, u64 b) { return a > b ? a : b; }

typedef struct { u8 codec, effort, tab_bits, recompress, signals, dedup, text; u32 group, max_groups; size_t frame; } Level;
static const Level LEVELS[10] = {
    /*      codec                   eff tab rec sig ded txt  group     groups frame */
    { CODEC_LZ,                0,  0,  0,  0,  0,  0,  0,         1,   (size_t)64 << 20 },
    { CODEC_LZ,                1,  0,  0,  0,  1,  0,  4u << 20,  64,  (size_t)64 << 20 },
    { CODEC_LZ,                2,  0,  1,  0,  1,  0,  4u << 20,  64,  (size_t)64 << 20 },
    { CODEC_LZ,                3,  0,  1,  1,  1,  0,  8u << 20,  64,  (size_t)64 << 20 },
    { CODEC_LZ,                4,  0,  1,  1,  1,  0,  8u << 20,  64,  (size_t)64 << 20 },
    { CODEC_LZ,                5,  0,  1,  1,  1,  0,  16u << 20, 64,  (size_t)256 << 20 },
    { CODEC_SKIP | CODEC_LITE, 0,  18, 1,  1,  1,  1,  1u << 19,  32,  (size_t)256 << 20 },
    { CODEC_SKIP | CODEC_FULL, 0,  18, 1,  1,  1,  0,  1u << 19,  32,  (size_t)256 << 20 },
    { CODEC_SKIP | CODEC_FULL, 0,  19, 1,  1,  1,  0,  4u << 20,  8,   (size_t)256 << 20 },
    { CODEC_SKIP | CODEC_MAX,  0,  20, 1,  1,  1,  0,  1u << 30,  1,   (size_t)512 << 20 },
};

/* ---------- segment lists and groups ---------- */
/* block, at: for sorted text, whose jobs are the sections of blocks, beginning at a certain segment */
typedef struct { int kind; const u32 *seg; size_t cnt, bytes, block, at; Rc c; const u8 *in; size_t in_n; int err; } Job;
typedef struct { const u32 *seg; size_t cnt, n; u8 *sorted; u32 row[BWT_ROWS]; } Text;
typedef struct {
    u8 *t;
    size_t n, nseg;
    u8 *kind;
    u32 *par;
    int codec, effort, tab_bits, dec;
    u32 *list[SEG_KINDS];
    size_t cnt[SEG_KINDS], bytes[SEG_KINDS];
    u32 groups[SEG_KINDS], warm;                /* warm: segments coded before the groups fork */
    Job *job;
    int njob, base;
    size_t model_bytes;
    Mix *model;                                 /* after the warm-up, cloned by every group */
    Text *text;                                 /* groups of SEG_TEXT: the blocks */
    int err;
} Plan;

static size_t seg_len(const Plan *p, size_t i) { return min_sz(SEG, p->n - i * SEG); }

static void list_segments(Env *e, Plan *p) {
    for (size_t i = 0; i < p->nseg; i++) p->cnt[p->kind[i]]++;
    for (int k = 0; k < SEG_KINDS; k++) { p->list[k] = sch_alloc_raw(e, (p->cnt[k] + 1) * sizeof(u32)); p->cnt[k] = 0; }
    for (size_t i = 0; i < p->nseg; i++) {
        const int k = p->kind[i];
        p->list[k][p->cnt[k]++] = (u32)i;
        p->bytes[k] += seg_len(p, i);
    }
}
static void add_job(Plan *p, int kind, size_t i0, size_t i1) {
    Job *j = &p->job[p->njob++];
    j->kind = kind;
    j->seg = p->list[kind] + i0;
    j->cnt = i1 - i0;
    for (size_t i = i0; i < i1; i++) j->bytes += seg_len(p, p->list[kind][i]);
}
/* Order: warm-up, sorted text, signals, general groups. Everything but the general groups can start at once. */
static int make_jobs(Env *e, Plan *p) {
    size_t total = 1 + p->cnt[SEG_TEXT] / BWT_SECTION;
    for (int k = 0; k < SEG_KINDS; k++) total += p->groups[k];
    p->job = sch_alloc(e, total * sizeof *p->job);
    int first = 0;
    if (p->warm) add_job(p, SEG_GEN, 0, p->warm);
    const size_t blocks = p->groups[SEG_TEXT], segments = p->cnt[SEG_TEXT];
    p->text = sch_alloc(e, (blocks + 1) * sizeof *p->text);
    for (size_t b = 0; b < blocks; b++) {
        Text *x = &p->text[b];
        const size_t i0 = segments * b / blocks;
        x->seg = p->list[SEG_TEXT] + i0;
        x->cnt = segments * (b + 1) / blocks - i0;
        const size_t sections = (x->cnt + BWT_SECTION - 1) / BWT_SECTION;
        for (size_t i = 0; i < sections; i++) {
            Job *j = &p->job[p->njob];
            j->block = b;
            j->at = x->cnt * i / sections;
            add_job(p, SEG_TEXT, i0 + j->at, i0 + x->cnt * (i + 1) / sections);
            x->n += j->bytes;
        }
    }
    for (int k = SEG_RAW - 1; k >= SEG_GEN; k--) {
        const size_t w = k == SEG_GEN ? p->warm : 0, m = p->cnt[k] - w, G = p->groups[k];
        if (k == SEG_GEN) first = p->njob;
        for (size_t g = 0; g < G; g++) add_job(p, k, w + m * g / G, w + m * (g + 1) / G);
    }
    p->model_bytes = p->groups[SEG_GEN] ? (size_t)(p->warm + (p->cnt[SEG_GEN] - p->warm + p->groups[SEG_GEN] - 1) / p->groups[SEG_GEN]) * SEG : 0;
    return first;
}

static void gather(const Plan *p, const u32 *seg, size_t cnt, u8 *to) {
    for (size_t i = 0; i < cnt; i++) memcpy(to + i * SEG, p->t + (size_t)seg[i] * SEG, seg_len(p, seg[i]));
}
static void scatter(const Plan *p, const u32 *seg, size_t cnt, const u8 *from) {
    for (size_t i = 0; i < cnt; i++) memcpy(p->t + (size_t)seg[i] * SEG, from + i * SEG, seg_len(p, seg[i]));
}
/* parameter of the segment that continues the same recording */
static u32 next_par(int kind, u32 par) {
    if (kind != SEG_MONO && kind != SEG_STEREO) return par;
    const u32 frame = (par & SIG_24 ? 3u : 2u) * (kind == SEG_STEREO ? 2 : 1);
    return (par & (SIG_PHASE(1) - 1)) | SIG_PHASE(((par >> 15) + frame * SEG - SEG) % frame);
}
static int continues(const Plan *p, u32 a, u32 b) { return b == a + 1 && p->par[b] == next_par(p->kind[a], p->par[a]); }

static void run_job(void *ctx, int n) {
    Plan *p = ctx;
    Job *j = &p->job[p->base + n];
    Env env, *e = &env;
    sch_env_init(e);
    if (setjmp(e->jb)) { j->err = e->err; sch_env_free(e); return; }
    Rc *c = sch_alloc(e, sizeof *c);
    if (p->dec) rc_start_dec(c, e, j->in, j->in_n);
    else rc_start_enc(c, e);
    const int fork = p->warm && j->kind == SEG_GEN && p->base + n > 0;
    const size_t pre = fork ? (size_t)p->warm * SEG : 0;
    u8 *s = sch_alloc_raw(e, pre + j->bytes + 8);
    if (fork) gather(p, p->list[SEG_GEN], p->warm, s);
    if (!p->dec && j->kind == SEG_TEXT) memcpy(s, p->text[j->block].sorted + j->at * SEG, j->bytes);
    else if (!p->dec) gather(p, j->seg, j->cnt, s + pre);
    if (j->kind == SEG_GEN && p->codec == CODEC_LZ) {
        if (p->dec) lz_decode(e, c, s, j->bytes);
        else lz_encode(e, c, s, j->bytes, p->effort);
    } else if (j->kind == SEG_TEXT) {
        u32 *row = p->text[j->block].row;
        for (int i = 0; i < BWT_ROWS && !j->at; i++) row[i] = rc_bits(c, 32, row[i]);
        bwt_code(e, c, s, j->bytes);
    } else if (j->kind == SEG_GEN) {
        Mix *m = fork ? mix_clone(e, p->model) : mix_new(e, p->model_bytes, (p->codec & 3) - CODEC_LITE, p->tab_bits, p->codec >> 2);
        for (size_t i = 0, k; i < j->cnt; i = k) { /* merge equal neighbours: pixel rows go on */
            k = i + 1;
            while (k < j->cnt && continues(p, j->seg[k - 1], j->seg[k])) k++;
            mix_code(m, c, s, pre + i * SEG, min_sz(pre + k * SEG, pre + j->bytes), p->par[j->seg[i]]);
        }
        if (p->warm && !fork) p->model = mix_detach(e, m);
    } else {
        Sig *g = sig_new(e);
        for (size_t i = 0, k; i < j->cnt; i = k) {
            k = i + 1;
            while (k < j->cnt && continues(p, j->seg[k - 1], j->seg[k])) k++;
            sig_code(g, c, s, i * SEG, min_sz(k * SEG, j->bytes), j->kind, p->par[j->seg[i]], 0);
        }
    }
    if (p->dec) scatter(p, j->seg, j->cnt, s + pre);
    rc_finish(c);
    j->c = *c;
    if (!p->dec) sch_detach(e, c->out.b);
    sch_env_free(e);
}
static void sort_block(void *ctx, int b) {
    Plan *p = ctx;
    Text *x = &p->text[b];
    Env env, *e = &env;
    sch_env_init(e);
    if (setjmp(e->jb)) { p->err = e->err; sch_env_free(e); return; }
    u8 *s = sch_alloc_raw(e, x->n + SEG);
    gather(p, x->seg, x->cnt, s);
    bwt_sort(e, s, x->n, x->sorted, x->row);
    sch_env_free(e);
}
static void run_jobs(Env *e, Plan *p, int threads, int first) {
    const int blocks = (int)p->groups[SEG_TEXT];
    if (!p->dec && blocks) {
        for (int b = 0; b < blocks; b++) p->text[b].sorted = sch_alloc_raw(e, p->text[b].n);
        sch_parallel(threads, blocks, sort_block, p);
        if (p->err) sch_fail(e, p->err);
    }
    p->base = 0;
    sch_parallel(threads, first, run_job, p);
    int err = 0;
    for (int i = 0; i < first; i++) if (p->job[i].err) err = p->job[i].err;
    for (int b = 0; b < blocks && !err; b++) {
        const Text *x = &p->text[b];
        if (p->dec) bwt_restore(e, threads, p->t, x->seg, x->n, x->row);
        else sch_free(e, x->sorted);
    }
    if (!err) {
        p->base = first;
        sch_parallel(threads, p->njob - first, run_job, p);
        for (int i = first; i < p->njob; i++) if (p->job[i].err) err = p->job[i].err;
    }
    if (p->model) mix_free_detached(p->model);
    p->model = NULL;
    if (!p->dec) for (int i = 0; i < p->njob; i++) if (!p->job[i].err) sch_adopt(e, p->job[i].c.out.b);
    if (err) sch_fail(e, err);
}

/* Fuzzers must get past the checksums to reach the interesting code */
#if defined(FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION)
#define CHECKSUM_OK(x) ((void)(x), 1)
#else
#define CHECKSUM_OK(x) (x)
#endif

/* ---------- header ---------- */
typedef struct { int level, flags; u64 content, body, memory; size_t size; } Header;

static void put_header(Buf *o, const Header *h) {
    const size_t at = o->n;
    buf_put(o, "SCHT", 4);
    buf_u8(o, FORMAT_VERSION << 4 | (unsigned)h->level);
    buf_u8(o, (unsigned)h->flags);
    buf_varint(o, h->content);
    buf_varint(o, h->body);
    buf_varint(o, h->memory);
    const u64 x = sch_xxh64(o->b + at, o->n - at, 0);
    buf_u8(o, (unsigned)x & 255);
    buf_u8(o, (unsigned)(x >> 8) & 255);
}
static int get_header(const u8 *b, size_t n, Header *h) {
    static const u8 magic[4] = { 'S', 'C', 'H', 'T' };
    if (memcmp(b, magic, min_sz(n, 4))) return SCHEAT_ERROR_FORMAT;
    if (n < 6) return SCHEAT_ERROR_TRUNCATED;
    if (b[4] >> 4 != FORMAT_VERSION) return SCHEAT_ERROR_VERSION;
    h->level = b[4] & 15;
    h->flags = b[5];
    size_t p = 6;
    u64 v[3];
    for (int k = 0; k < 3; k++) {
        v[k] = 0;
        for (int s = 0;; s += 7) {
            if (p >= n) return SCHEAT_ERROR_TRUNCATED;
            if (s > 42) return SCHEAT_ERROR_CORRUPT;
            v[k] |= (u64)(b[p] & 127) << s;
            if (b[p++] < 128) break;
        }
    }
    if (p + 2 > n) return SCHEAT_ERROR_TRUNCATED;
    const u64 x = sch_xxh64(b, p, 0);
    if (!CHECKSUM_OK(b[p] == (x & 255) && b[p + 1] == (x >> 8 & 255))) return SCHEAT_ERROR_CORRUPT;
    if (h->flags & ~(int)(F_ARCHIVE | F_STORED | F_LAYERS | F_CODE | F_TEXT)) return SCHEAT_ERROR_VERSION; /* features we do not know */
    if (h->level > 9 || v[0] > SCHEAT_FRAME_MAX || v[2] > MEMORY_MAX) return SCHEAT_ERROR_CORRUPT;
    h->content = v[0];
    h->body = v[1];
    h->memory = v[2];
    h->size = p + 2;
    return SCHEAT_OK;
}

/* ---------- compression ---------- */
static void store_frame(const u8 *src, size_t n, int level, int flags, Buf *out) {
    const Header h = { level, flags | F_STORED, n, (u64)n + 8, 0, 0 };
    buf_need(out, n + SCHEAT_HEADER_MAX + 8);
    put_header(out, &h);
    buf_put(out, src, n);
    buf_le64(out, sch_xxh64(src, n, 0));
}
typedef struct { int id; size_t org, sn; const u8 *side; } Layer;
/* Memory that a layer needs while it is undone: its data and, unless that is the content, its result */
static u64 layer_memory(const Layer *l, int nl, int i, u64 tn) {
    return (i + 1 < nl ? l[i + 1].org : tn) + (i && l[i].id != LAYER_BRANCH ? l[i].org : 0);
}
/* The memory figure of the header: content, plus the larger of the two stages of decoding (coding the
 * segments; undoing the layers). scratch: extra memory for rebuilding the most demanding stream */
static u64 plan_memory(const Plan *p, u64 content, const Layer *l, int nl, u64 scratch) {
    u64 m = nl ? p->n : 0, coding = 0, stage = 0;
    if (p->groups[SEG_GEN]) {
        const u64 model = p->codec == CODEC_LZ ? lz_memory() : mix_memory(p->model_bytes, (p->codec & 3) - CODEC_LITE, p->tab_bits, p->codec >> 2);
        coding = p->bytes[SEG_GEN] / p->groups[SEG_GEN] + (p->warm ? 2 * model : model);
    }
    if (p->groups[SEG_TEXT]) {
        coding = max_u64(coding, bwt_memory(p->bytes[SEG_TEXT] / p->groups[SEG_TEXT] + SEG));
    }
    m += coding;
    for (int i = 0; i < nl; i++) stage = max_u64(stage, layer_memory(l, nl, i, p->n));
    return content + max_u64(m, stage + scratch);
}

/* Groups for that many bytes of general data */
static size_t group_count(const Level *L, size_t bytes) {
    size_t G = bytes / GROUP(L);
    if (G > L->max_groups) G = L->max_groups;
    if (L->codec != CODEC_LZ && G > 4) { /* 8 MB each; a multiple of 4 keeps 2 or 4 threads busy to the end */
        const size_t k = bytes >> 23 & ~(size_t)3;
        if (G > k) G = k < 4 ? 4 : k;
    }
    return G ? G : 1;
}
static void compress_frame(Env *e, const u8 *src, size_t n, const scheat_params *prm, int flags, Buf *out) {
    const Level *L = &LEVELS[prm->level];
    const int threads = prm->threads;
    if (!prm->level || n < 16) { store_frame(src, n, prm->level, flags, out); return; }

    /* 1. transformations */
    Layer layer[MAX_LAYERS];
    int nl = 0;
    Hints hints = { NULL, 0, 0 };
    u8 *cur = (u8 *)(uintptr_t)src;             /* never written unless `owned` */
    size_t cn = n;
    int owned = 0;
    u64 scratch = 0;
    Ranges fresh = { NULL, 0 };
    /* the decoder refuses anything larger */
    const u64 cap = min_u64(T_MAX, (u64)n * 64 + (64u << 20) + SEG);
#define PUSH(ID) do { layer[nl].id = (ID); layer[nl].org = cn; layer[nl].side = side.b; layer[nl].sn = side.n; nl++; } while (0)
    if (L->recompress && !prm->no_recompress)
        for (int depth = 0; depth < 3 && cn < cap; depth++) {
            Buf t = { NULL, 0, 0, 0, e }, side = { NULL, 0, 0, 0, e };
            if (!recompress_forward(e, threads, cur, cn, (size_t)min_u64(1u << 30, cap - cn), &t, &side, &hints, &fresh, &scratch)) break;
            PUSH(LAYER_RECOMPRESS);
            if (owned) sch_free(e, cur);
            cur = t.b;
            cn = t.n;
            owned = 1;
        }
    if (L->signals) { media_scan(e, cur, cn, &hints); hints_sort(&hints); }
    for (int k = 0; k < 3 && L->dedup; k++) { /* machine code; long repeats */
        Buf t = { NULL, 0, 0, 0, e }, side = { NULL, 0, 0, 0, e };
        const int id = k == 0 ? (arm64_forward(e, threads, cur, cn, &t, &side, &hints) ? LAYER_ARM64 : 0)
                     : k == 1 ? (split_forward(e, threads, cur, cn, &t, &side, &hints) ? LAYER_SPLIT : 0)
                              : dedup_forward(e, cur, cn, group_count(L, cn), &t, &side, &hints);
        if (id) {
            PUSH(id);
            if (id == LAYER_ARM64) flags |= F_CODE;
            else if (id >= LAYER_SPLIT) flags |= F_LAYERS;
            if (owned) sch_free(e, cur);
            cur = t.b;
            cn = t.n;
            owned = 1;
        }
    }
#undef PUSH

    /* 2. how is each segment modelled? */
    Plan *p = sch_alloc(e, sizeof *p);
    p->t = cur;
    p->n = cn;
    p->nseg = (cn + SEG - 1) / SEG;
    p->kind = sch_alloc(e, p->nseg + 1);
    p->par = sch_alloc(e, (p->nseg + 1) * sizeof(u32));
    p->codec = L->codec;
    p->effort = L->effort;
    p->tab_bits = L->tab_bits;
    Analysis A = { cur, cn, p->nseg, p->kind, p->par, &hints, L->codec != CODEC_LZ, L->signals, 0 };
    analyse(e, threads, &A);
    if (L->text) find_text(e, threads, &A, (L->codec & 3) - CODEC_LITE, L->tab_bits);
    list_segments(e, p);

    /* 3. groups that can be coded in parallel */
    const size_t G = group_count(L, p->bytes[SEG_GEN]);
    p->groups[SEG_GEN] = p->cnt[SEG_GEN] ? (u32)G : 0;
    if (L->codec != CODEC_LZ && G > 1) { /* learn once, then fork: a twelfth of the data, 256 KB to 2 MB */
        const size_t w = p->cnt[SEG_GEN] / 12;
        p->warm = (u32)(w < 8 ? 8 : w > 64 ? 64 : w);
        if (p->warm + G > p->cnt[SEG_GEN]) { p->warm = 0; p->groups[SEG_GEN] = 1; }
    }
    for (int k = SEG_MONO; k < SEG_RAW; k++) {
        size_t g = p->bytes[k] / SIG_GROUP;
        g = g > MAX_GROUPS ? MAX_GROUPS : g;
        p->groups[k] = p->cnt[k] ? (u32)(g ? g : 1) : 0;
    }
    p->groups[SEG_TEXT] = (u32)((p->cnt[SEG_TEXT] + BWT_BLOCK - 1) / BWT_BLOCK);
    if (p->cnt[SEG_TEXT] || (p->cnt[SEG_GEN] && p->codec & CODEC_SKIP)) flags |= F_TEXT;
    run_jobs(e, p, threads, make_jobs(e, p));

    /* 4. write it all down */
    Buf b = { NULL, 0, 0, 0, e };
    buf_varint(&b, (u64)nl);
    for (int i = 0; i < nl; i++) { buf_u8(&b, (unsigned)layer[i].id); buf_varint(&b, layer[i].org); buf_varint(&b, layer[i].sn); }
    buf_varint(&b, cn);
    for (size_t i = 0, k; i < p->nseg; i = k) { /* runs of segments: kind, count, parameter */
        k = i + 1;
        while (k < p->nseg && p->kind[k] == p->kind[i] && continues(p, (u32)(k - 1), (u32)k)) k++;
        buf_varint(&b, (u64)(k - i - 1) << 3 | p->kind[i]);
        if (p->kind[i] < SEG_RAW) buf_varint(&b, p->par[i]);
        if (p->kind[i] == SEG_GEN && p->par[i] >= PAR_CODE) flags |= F_CODE;
    }
    if (p->cnt[SEG_GEN]) {
        buf_u8(&b, (unsigned)p->codec << 5 | (unsigned)p->tab_bits);
        buf_varint(&b, p->warm);
    }
    for (int k = 0; k < SEG_KINDS; k++) if (k != SEG_RAW && p->cnt[k]) buf_varint(&b, p->groups[k]);
    for (int i = 0; i < p->njob; i++) buf_varint(&b, p->job[i].c.out.n);
    u64 total = b.n + p->bytes[SEG_RAW] + 8;
    for (int i = 0; i < nl; i++) total += layer[i].sn;
    for (int i = 0; i < p->njob; i++) total += p->job[i].c.out.n;
    if (total >= (u64)n + 8) { store_frame(src, n, prm->level, flags & ~(int)(F_LAYERS | F_CODE | F_TEXT), out); return; }
    const Header h = { prm->level, flags, n, total, (plan_memory(p, n, layer, nl, scratch) + (1u << 20) - 1) >> 20, 0 };
    buf_need(out, (size_t)total + SCHEAT_HEADER_MAX);
    put_header(out, &h);
    buf_put(out, b.b, b.n);
    for (int i = 0; i < nl; i++) buf_put(out, layer[i].side, layer[i].sn);
    for (int i = 0; i < p->njob; i++) buf_put(out, p->job[i].c.out.b, p->job[i].c.out.n);
    for (size_t i = 0; i < p->cnt[SEG_RAW]; i++) buf_put(out, cur + (size_t)p->list[SEG_RAW][i] * SEG, seg_len(p, p->list[SEG_RAW][i]));
    buf_le64(out, sch_xxh64(src, n, 0));
}

/* ---------- decompression ---------- */
static void decompress_body(Env *e, const u8 *b, size_t n, const Header *h, int threads, u8 *dst) {
    const size_t content = (size_t)h->content;
    Rd r = { b, n - 8, 0, e };                  /* the checksum follows */
    if (h->flags & F_STORED) {
        if (r.n != content) CORRUPT(e);
        if (content) memcpy(dst, b, content);
        return;
    }
    Layer layer[MAX_LAYERS];
    const u64 count = rd_varint(&r);
    if (count > MAX_LAYERS) CORRUPT(e);
    const int nl = (int)count;
    const u64 cap = (u64)content * 64 + (64u << 20) + SEG;
    for (int i = 0; i < nl; i++) {
        layer[i].id = (int)rd_u8(&r);
        const u64 org = rd_varint(&r), sn = rd_varint(&r);
        const int id = layer[i].id, need = id == LAYER_ARM64 ? F_CODE : id > LAYER_DEDUP ? F_LAYERS : 0;
        if (id < LAYER_RECOMPRESS || id > LAYER_ARM64 || (h->flags & need) != need) CORRUPT(e);
        if (org > T_MAX || org > cap || sn > n || (i == 0 && org != content)) CORRUPT(e);
        layer[i].org = (size_t)org;
        layer[i].sn = (size_t)sn;
    }
    const u64 tn = rd_varint(&r);
    if (tn > T_MAX || tn > cap || (!nl && tn != content)) CORRUPT(e);

    Plan *p = sch_alloc(e, sizeof *p);
    p->dec = 1;
    p->n = (size_t)tn;
    p->nseg = (p->n + SEG - 1) / SEG;
    p->kind = sch_alloc(e, p->nseg + 1);
    p->par = sch_alloc(e, (p->nseg + 1) * sizeof(u32));
    for (size_t i = 0; i < p->nseg;) {
        const u64 v = rd_varint(&r), cnt = (v >> 3) + 1;
        const int kind = (int)(v & 7);
        if (kind >= SEG_KINDS || cnt > p->nseg - i || (kind == SEG_TEXT && !(h->flags & F_TEXT))) CORRUPT(e);
        u64 par = 0;
        if (kind < SEG_RAW) {
            par = rd_varint(&r);
            if (par >> 32) CORRUPT(e);
            if (kind == SEG_GEN && par >= PAR_CODE) { if (!(h->flags & F_CODE) || !PAR_CODE_OK(par)) CORRUPT(e); }
            else if (kind == SEG_GEN ? par >> 14 && (par & 16383) < 32 : !sig_par_ok(kind, (u32)par)) CORRUPT(e);
        }
        for (u64 k = 0; k < cnt; k++, i++) {
            p->kind[i] = (u8)kind;
            p->par[i] = k ? next_par(kind, p->par[i - 1]) : (u32)par;
        }
    }
    list_segments(e, p);
    if (p->cnt[SEG_GEN]) {
        const unsigned v = rd_u8(&r);
        p->codec = (int)(v >> 5);
        p->tab_bits = (int)(v & 31);
        const u64 w = rd_varint(&r);
        if (p->codec == CODEC_SKIP || (p->codec > CODEC_SKIP && !(h->flags & F_TEXT)) || p->tab_bits > TAB_BITS_MAX || (p->codec != CODEC_LZ && p->tab_bits < 10) || w > p->cnt[SEG_GEN] || (p->codec == CODEC_LZ && w)) CORRUPT(e);
        p->warm = (u32)w;
    }
    for (int k = 0; k < SEG_KINDS; k++)
        if (k != SEG_RAW && p->cnt[k]) {
            const u64 g = rd_varint(&r);
            if (!g || g > MAX_GROUPS || g + (k ? 0 : p->warm) > p->cnt[k] || (k == SEG_TEXT && p->cnt[k] > g * BWT_BLOCK)) CORRUPT(e);
            p->groups[k] = (u32)g;
        }
    const int first = make_jobs(e, p);
    /* the header must not understate the memory: callers rely on it for their limit */
    if ((plan_memory(p, content, layer, nl, 0) + (1u << 20) - 1) >> 20 > h->memory) CORRUPT(e);
    for (int i = 0; i < p->njob; i++) {
        const u64 l = rd_varint(&r);
        if (l > n) CORRUPT(e);
        p->job[i].in_n = (size_t)l;
    }
    for (int i = 0; i < nl; i++) layer[i].side = rd_bytes(&r, layer[i].sn);
    for (int i = 0; i < p->njob; i++) p->job[i].in = rd_bytes(&r, p->job[i].in_n);
    u8 *t = nl ? sch_alloc_raw(e, p->n + 1) : dst;
    p->t = t;
    if (p->bytes[SEG_RAW] != r.n - r.pos) CORRUPT(e);
    for (size_t i = 0; i < p->cnt[SEG_RAW]; i++) {
        const size_t l = seg_len(p, p->list[SEG_RAW][i]);
        memcpy(t + (size_t)p->list[SEG_RAW][i] * SEG, rd_bytes(&r, l), l);
    }
    run_jobs(e, p, threads, first);

    size_t cn = p->n;
    for (int i = nl; i-- > 0;) {
        const u64 scratch = (h->memory << 20) - content - layer_memory(layer, nl, i, tn); /* not negative: see above */
        const size_t org = layer[i].org;
        if (layer[i].id == LAYER_BRANCH) {
            if (org != cn) CORRUPT(e);
            branch_inverse(e, t, cn, layer[i].side, layer[i].sn);
            if (!i) memcpy(dst, t, cn);
            continue;
        }
        u8 *o = i ? sch_alloc_raw(e, org + 1) : dst;
        if (layer[i].id == LAYER_DEDUP || layer[i].id == LAYER_COPIES) dedup_inverse(e, t, cn, layer[i].side, layer[i].sn, o, org, layer[i].id);
        else if (layer[i].id == LAYER_ARM64) arm64_inverse(e, t, cn, layer[i].side, layer[i].sn, o, org);
        else if (layer[i].id == LAYER_SPLIT) split_inverse(e, t, cn, layer[i].side, layer[i].sn, o, org);
        else recompress_inverse(e, threads, t, cn, layer[i].side, layer[i].sn, o, org, scratch);
        sch_free(e, t);
        t = o;
        cn = org;
    }
}

/* ---------- public API ---------- */
const char *scheat_version(void) { return SCHEAT_VERSION_STRING; }
const char *scheat_strerror(int s) {
    switch (s) {
    case SCHEAT_OK: return "success";
    case SCHEAT_ERROR_ARGUMENT: return "invalid argument";
    case SCHEAT_ERROR_MEMORY: return "out of memory";
    case SCHEAT_ERROR_DST_SIZE: return "output buffer too small";
    case SCHEAT_ERROR_FORMAT: return "not in Scheat format";
    case SCHEAT_ERROR_VERSION: return "written by a newer version of Scheat";
    case SCHEAT_ERROR_CORRUPT: return "data is damaged";
    case SCHEAT_ERROR_CHECKSUM: return "checksum mismatch: data is damaged";
    case SCHEAT_ERROR_TRUNCATED: return "unexpected end of data";
    case SCHEAT_ERROR_LIMIT: return "a configured limit was exceeded";
    default: return "unknown error";
    }
}
void scheat_params_init(scheat_params *p, int level) {
    memset(p, 0, sizeof *p);
    p->level = level;
}
static int fix_threads(int t) {
    if (t <= 0) t = sch_cpu_count();
    return t > SCHEAT_MAX_THREADS ? SCHEAT_MAX_THREADS : t;
}
static int fix_params(scheat_params *q, const scheat_params *p) {
    if (p) *q = *p;
    else scheat_params_init(q, SCHEAT_LEVEL_DEFAULT);
    if (q->level < SCHEAT_LEVEL_MIN || q->level > SCHEAT_LEVEL_MAX || q->frame_size > SCHEAT_FRAME_MAX) return 0;
    if (!q->frame_size) q->frame_size = LEVELS[q->level].frame;
    if (q->frame_size < 65536) q->frame_size = 65536;
    q->threads = fix_threads(q->threads);
    return 1;
}
size_t scheat_default_frame_size(int level) { return LEVELS[level < 0 ? 0 : level > 9 ? 9 : level].frame; }
size_t scheat_compress_bound(size_t n) { return n + (n / 65536 + 1) * (SCHEAT_HEADER_MAX + 8); }

/* One frame in its own Env: whatever it needed is gone afterwards. The result is detached. */
static int one_frame(const u8 *src, size_t n, const scheat_params *p, int flags, u8 **out, size_t *out_len) {
    Env env, *e = &env;
    sch_env_init(e);
    if (setjmp(e->jb)) { sch_env_free(e); return e->err; }
    Buf *o = sch_alloc(e, sizeof *o);
    o->e = e;
    compress_frame(e, src, n, p, flags, o);
    *out = sch_detach(e, o->b);
    *out_len = o->n;
    sch_env_free(e);
    return SCHEAT_OK;
}
/* Compress [src, src + n) as a sequence of frames; the caller owns the result */
static int compress_all(uint8_t **out, size_t *out_len, const u8 *src, size_t n, const scheat_params *p, int flags) {
    sch_tables_init();
    if (n <= p->frame_size) return one_frame(src, n, p, flags, out, out_len);
    u8 *all = NULL;
    size_t len = 0;
    for (size_t at = 0; at < n; at += min_sz(n - at, p->frame_size)) {
        u8 *f = NULL;
        size_t fl = 0;
        const int err = one_frame(src + at, min_sz(n - at, p->frame_size), p, flags, &f, &fl);
        u8 *more = err ? NULL : sch_resize_detached(all, len, len + fl);
        if (!more) { sch_free_detached(f); sch_free_detached(all); return err ? err : SCHEAT_ERROR_MEMORY; }
        memcpy(more + len, f, fl);
        sch_free_detached(f);
        all = more;
        len += fl;
    }
    *out = all;
    *out_len = len;
    return SCHEAT_OK;
}
scheat_status scheat_compress_alloc(uint8_t **out, size_t *out_len, const void *src, size_t src_len, const scheat_params *params) {
    scheat_params p;
    if (!out || !out_len || (!src && src_len) || !fix_params(&p, params)) return SCHEAT_ERROR_ARGUMENT;
    return (scheat_status)compress_all(out, out_len, src, src_len, &p, 0);
}
scheat_status scheat_compress_frame(uint8_t **out, size_t *out_len, const void *src, size_t src_len, const scheat_params *params, int flags) {
    scheat_params p;
    if (!out || !out_len || (!src && src_len) || src_len > SCHEAT_FRAME_MAX || flags & ~SCHEAT_FLAG_ARCHIVE || !fix_params(&p, params)) return SCHEAT_ERROR_ARGUMENT;
    p.frame_size = SCHEAT_FRAME_MAX;
    return (scheat_status)compress_all(out, out_len, src, src_len, &p, flags);
}
void scheat_free(void *p) { sch_free_detached(p); }
scheat_status scheat_compress(void *dst, size_t *dst_len, const void *src, size_t src_len, const scheat_params *params) {
    if (!dst_len || (!dst && *dst_len)) return SCHEAT_ERROR_ARGUMENT;
    uint8_t *o;
    size_t n;
    scheat_status s = scheat_compress_alloc(&o, &n, src, src_len, params);
    if (s) return s;
    if (n > *dst_len) s = SCHEAT_ERROR_DST_SIZE;
    else memcpy(dst, o, n);
    *dst_len = n;
    scheat_free(o);
    return s;
}

scheat_status scheat_frame_info(scheat_info *info, const void *src, size_t src_len) {
    if (!info || !src) return SCHEAT_ERROR_ARGUMENT;
    Header h;
    const int s = get_header(src, src_len, &h);
    if (s) return (scheat_status)s;
    info->content_size = h.content;
    info->frame_size = h.size + h.body;
    info->memory = h.memory << 20;
    info->level = h.level;
    info->flags = h.flags & SCHEAT_FLAG_ARCHIVE;
    return SCHEAT_OK;
}
/* Sum of the content of all frames; checks headers and limits */
static int measure(const u8 *b, size_t n, const scheat_dparams *d, u64 *total) {
    *total = 0;
    if (!n) return SCHEAT_ERROR_TRUNCATED;
    for (size_t p = 0; p < n;) {
        Header h;
        const int s = get_header(b + p, n - p, &h);
        if (s) return s;
        if (h.body < 8) return SCHEAT_ERROR_CORRUPT;
        if (h.body > n - p - h.size) return SCHEAT_ERROR_TRUNCATED;
        *total += h.content;
        if (d && ((d->max_output && *total > d->max_output) || (d->max_memory && h.memory << 20 > d->max_memory))) return SCHEAT_ERROR_LIMIT;
        p += h.size + (size_t)h.body;
    }
    return *total > SIZE_MAX / 2 ? SCHEAT_ERROR_MEMORY : SCHEAT_OK;
}
static int open_frame(u8 *dst, const u8 *body, const Header *h, int threads) {
    Env env, *e = &env;
    sch_env_init(e);
    if (setjmp(e->jb)) { sch_env_free(e); return e->err; }
    decompress_body(e, body, (size_t)h->body, h, threads, dst);
    sch_env_free(e);
    const u8 *x = body + h->body - 8;
    const int same = sch_xxh64(dst, (size_t)h->content, 0) == ((u64)le32(x) | (u64)le32(x + 4) << 32);
    return CHECKSUM_OK(same) ? SCHEAT_OK : SCHEAT_ERROR_CHECKSUM;
}
static int decompress_all(u8 *dst, const u8 *b, size_t n, const scheat_dparams *d) { /* headers were checked by measure() */
    const int most = fix_threads(d ? d->threads : 0);
    for (size_t p = 0; p < n;) {
        Header h;
        const int bad = get_header(b + p, n - p, &h);
        if (bad) return bad;
        int threads = most;
        if (d && d->max_memory && h.memory) { /* every thread needs models of its own */
            const u64 fit = d->max_memory / (h.memory << 20);
            if (fit < (u64)threads) threads = (int)fit;
        }
        const int err = open_frame(dst, b + p + h.size, &h, threads);
        if (err) return err;
        dst += h.content;
        p += h.size + (size_t)h.body;
    }
    return SCHEAT_OK;
}
scheat_status scheat_decompress_alloc(uint8_t **out, size_t *out_len, const void *src, size_t src_len, const scheat_dparams *d) {
    if (!out || !out_len || (!src && src_len)) return SCHEAT_ERROR_ARGUMENT;
    u64 total;
    int s = measure(src, src_len, d, &total);
    if (s) return (scheat_status)s;
    sch_tables_init();
    u8 *o = sch_resize_detached(NULL, 0, (size_t)total + 1);
    if (!o) return SCHEAT_ERROR_MEMORY;
    s = decompress_all(o, src, src_len, d);
    if (s) { sch_free_detached(o); return (scheat_status)s; }
    *out = o;
    *out_len = (size_t)total;
    return SCHEAT_OK;
}
scheat_status scheat_decompress(void *dst, size_t *dst_len, const void *src, size_t src_len, const scheat_dparams *d) {
    if (!dst_len || (!dst && *dst_len) || (!src && src_len)) return SCHEAT_ERROR_ARGUMENT;
    u64 total;
    const int s = measure(src, src_len, d, &total);
    if (s) return (scheat_status)s;
    const size_t cap = *dst_len;
    *dst_len = (size_t)total;
    if (total > cap) return SCHEAT_ERROR_DST_SIZE;
    sch_tables_init();
    u8 none;
    return (scheat_status)decompress_all(dst ? dst : &none, src, src_len, d);
}
