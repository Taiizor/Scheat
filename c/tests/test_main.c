/* Tests of the C library. Run without arguments for everything, or name groups.
 * Copyright (c) 2026 Taiizor. MIT License. */
#include "scheat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks, failures;
#define CHECK(c, ...) do { checks++; if (!(c)) { failures++; printf("FAILED %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

typedef struct { uint8_t *b; size_t n; } Blob;
static Blob load(const char *dir, const char *name) {
    char path[1024];
    Blob r = { NULL, 0 };
    snprintf(path, sizeof path, "%s/%s/%s", TESTDATA, dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) { printf("cannot open %s\n", path); exit(2); }
    fseek(f, 0, SEEK_END);
    r.n = (size_t)ftell(f);
    rewind(f);
    r.b = malloc(r.n + 1);
    if (!r.b || fread(r.b, 1, r.n, f) != r.n) { printf("cannot read %s\n", path); exit(2); }
    fclose(f);
    return r;
}
/* Enough text to be sorted, in two sections */
static Blob generated(void) {
    Blob e = load("samples", "english.txt"), r = { NULL, 4300000 };
    r.b = malloc(r.n + 64);
    if (!r.b) exit(2);
    uint32_t x = 1;
    for (size_t n = 0, k; n < r.n; n += k) {
        x = x * 1103515245u + 12345u;
        k = 4 + (x >> 27);
        memcpy(r.b + n, e.b + (x >> 8) % (e.n - 64), k);
    }
    free(e.b);
    return r;
}
static Blob sample(const char *name) { return strcmp(name, "generated") ? load("samples", name) : generated(); }
static uint64_t rng = 88172645463325252ull;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return (uint32_t)(rng >> 32); }

/* the list of samples and the expected results of every implementation */
typedef struct { char name[64]; int level; size_t size, packed; char hash[17], packed_hash[17]; } Vector;
static Vector *vectors(size_t *n) {
    static Vector v[1000];
    static size_t count;
    if (!count) {
        FILE *f = fopen(TESTDATA "/vectors/manifest.txt", "r");
        char line[256];
        if (!f) { printf("testdata/vectors/manifest.txt is missing\n"); exit(2); }
        while (fgets(line, sizeof line, f) && count < 1000) {
            Vector *x = &v[count];
            unsigned long long s, p;
            if (line[0] != '#' && sscanf(line, "%63s %d %llu %16s %llu %16s", x->name, &x->level, &s, x->hash, &p, x->packed_hash) == 6) { x->size = (size_t)s; x->packed = (size_t)p; count++; }
        }
        fclose(f);
    }
    *n = count;
    return v;
}
/* XXH64, written independently of the library */
static uint64_t xxh64(const uint8_t *p, size_t len) {
    const uint64_t A = 11400714785074694791ull, B = 14029467366897019727ull, C = 1609587929392839161ull, D = 9650029242287828579ull, E = 2870177450012600261ull;
    const uint8_t *end = p + len;
    uint64_t h;
#define ROT(x, r) ((x) << (r) | (x) >> (64 - (r)))
#define RD8(q) ((uint64_t)(q)[0] | (uint64_t)(q)[1] << 8 | (uint64_t)(q)[2] << 16 | (uint64_t)(q)[3] << 24 | (uint64_t)(q)[4] << 32 | (uint64_t)(q)[5] << 40 | (uint64_t)(q)[6] << 48 | (uint64_t)(q)[7] << 56)
    if (len >= 32) {
        uint64_t v[4] = { A + B, B, 0, 0 - A };
        for (; end - p >= 32; p += 32) for (int i = 0; i < 4; i++) { v[i] += RD8(p + 8 * i) * B; v[i] = ROT(v[i], 31) * A; }
        h = ROT(v[0], 1) + ROT(v[1], 7) + ROT(v[2], 12) + ROT(v[3], 18);
        for (int i = 0; i < 4; i++) { uint64_t k = v[i] * B; h ^= ROT(k, 31) * A; h = h * A + D; }
    } else h = E;
    h += len;
    for (; end - p >= 8; p += 8) { uint64_t k = RD8(p) * B; h ^= ROT(k, 31) * A; h = ROT(h, 27) * A + D; }
    if (end - p >= 4) { h ^= ((uint64_t)p[0] | (uint64_t)p[1] << 8 | (uint64_t)p[2] << 16 | (uint64_t)p[3] << 24) * A; h = ROT(h, 23) * B + C; p += 4; }
    for (; p < end; p++) { h ^= *p * E; h = ROT(h, 11) * A; }
    h = (h ^ h >> 33) * B;
    h = (h ^ h >> 29) * C;
    return h ^ h >> 32;
}
static int same_hash(const uint8_t *p, size_t n, const char *hex) {
    char s[17];
    snprintf(s, sizeof s, "%016llx", (unsigned long long)xxh64(p, n));
    return !strcmp(s, hex);
}

static int roundtrip(const uint8_t *s, size_t n, const scheat_params *p, const char *what) {
    uint8_t *c = NULL, *d = NULL;
    size_t cn = 0, dn = 0;
    int e = scheat_compress_alloc(&c, &cn, s, n, p);
    CHECK(!e, "%s: compress: %s", what, scheat_strerror(e));
    if (e) return 0;
    CHECK(cn <= scheat_compress_bound(n), "%s: %zu exceeds the bound", what, cn);
    e = scheat_decompress_alloc(&d, &dn, c, cn, NULL);
    const int ok = !e && dn == n && !memcmp(d, s, n);
    CHECK(ok, "%s: level %d: %s", what, p ? p->level : -1, e ? scheat_strerror(e) : "content differs");
    if (!e) scheat_free(d);
    scheat_free(c);
    return ok;
}

static void test_api(void) {
    const char *msg = "The quick brown fox jumps over the lazy dog. The quick brown fox jumps over the lazy dog again.";
    const size_t n = strlen(msg);
    uint8_t c[512], d[512];
    size_t cn = sizeof c, dn = sizeof d;
    CHECK(!strcmp(scheat_version(), SCHEAT_VERSION_STRING), "version");
    CHECK(scheat_compress(c, &cn, msg, n, NULL) == SCHEAT_OK, "compress");
    CHECK(scheat_decompress(d, &dn, c, cn, NULL) == SCHEAT_OK && dn == n && !memcmp(d, msg, n), "decompress");
    size_t small = 10;
    CHECK(scheat_compress(c, &small, msg, n, NULL) == SCHEAT_ERROR_DST_SIZE && small == cn, "needed size is reported");
    small = 10;
    CHECK(scheat_decompress(d, &small, c, cn, NULL) == SCHEAT_ERROR_DST_SIZE && small == n, "needed size is reported");
    scheat_info info;
    CHECK(scheat_frame_info(&info, c, cn) == SCHEAT_OK && info.content_size == n && info.frame_size == cn && info.level == SCHEAT_LEVEL_DEFAULT, "info");
    for (size_t k = 0; k < 6; k++) CHECK(scheat_frame_info(&info, c, k) == SCHEAT_ERROR_TRUNCATED, "info with %zu bytes", k);
    CHECK(scheat_frame_info(&info, "PK\3\4abcdefgh", 12) == SCHEAT_ERROR_FORMAT, "foreign data");
    CHECK(scheat_decompress(d, &dn, msg, n, NULL) == SCHEAT_ERROR_FORMAT, "foreign data");
    dn = sizeof d;
    CHECK(scheat_decompress(d, &dn, c, 0, NULL) == SCHEAT_ERROR_TRUNCATED, "no data");
    scheat_params p;
    scheat_params_init(&p, 10);
    uint8_t *o = NULL;
    size_t on;
    CHECK(scheat_compress_alloc(&o, &on, msg, n, &p) == SCHEAT_ERROR_ARGUMENT, "level 10");
    p.level = -1;
    CHECK(scheat_compress_alloc(&o, &on, msg, n, &p) == SCHEAT_ERROR_ARGUMENT, "level -1");
    CHECK(scheat_compress_alloc(NULL, &on, msg, n, NULL) == SCHEAT_ERROR_ARGUMENT, "NULL output");
    CHECK(scheat_compress_alloc(&o, &on, NULL, 5, NULL) == SCHEAT_ERROR_ARGUMENT, "NULL input");
    CHECK(scheat_compress_alloc(&o, &on, NULL, 0, NULL) == SCHEAT_OK, "empty input");
    dn = 0;
    CHECK(scheat_decompress(NULL, &dn, o, on, NULL) == SCHEAT_OK && dn == 0, "empty content");
    scheat_free(o);
    scheat_free(NULL);
    /* an unknown format version or feature flag must be refused clearly */
    uint8_t v[512];
    memcpy(v, c, cn);
    v[4] = (uint8_t)(v[4] + 0x10);
    CHECK(scheat_frame_info(&info, v, cn) == SCHEAT_ERROR_VERSION, "newer version");
    /* concatenated frames decode to concatenated content */
    uint8_t two[1024];
    memcpy(two, c, cn);
    memcpy(two + cn, c, cn);
    dn = sizeof d;
    CHECK(scheat_decompress(d, &dn, two, 2 * cn, NULL) == SCHEAT_OK && dn == 2 * n && !memcmp(d + n, msg, n), "two frames");
    CHECK(scheat_compress_frame(&o, &on, msg, n, NULL, SCHEAT_FLAG_ARCHIVE) == SCHEAT_OK, "frame");
    CHECK(scheat_frame_info(&info, o, on) == SCHEAT_OK && info.flags == SCHEAT_FLAG_ARCHIVE, "flag survives");
    scheat_free(o);
    CHECK(scheat_compress_frame(&o, &on, msg, n, NULL, 64) == SCHEAT_ERROR_ARGUMENT, "unknown flag");
    for (int s = 0; s <= 10; s++) CHECK(strlen(scheat_strerror(s)) > 3, "message %d", s);
}

static void test_roundtrip(void) {
    size_t n;
    const Vector *v = vectors(&n);
    char what[128];
    scheat_params p;
    for (size_t i = 0; i < n; i++) {
        if ((i && !strcmp(v[i].name, v[i - 1].name)) || !strcmp(v[i].name, "generated")) continue; /* large: see test_vectors */
        Blob b = load("samples", v[i].name);
        for (int l = 0; l <= 9; l++) { scheat_params_init(&p, l); roundtrip(b.b, b.n, &p, v[i].name); }
        scheat_params_init(&p, 7);
        p.no_recompress = 1;
        roundtrip(b.b, b.n, &p, v[i].name);
        free(b.b);
    }
    /* sizes around the segment and header boundaries, several kinds of content */
    static const size_t sizes[] = { 0, 1, 2, 3, 7, 15, 16, 17, 100, 4095, 32767, 32768, 32769, 65535, 65537, 98305, 131071, 300001 };
    uint8_t *b = malloc(300001);
    for (int kind = 0; b && kind < 5; kind++)
        for (size_t k = 0; k < sizeof sizes / sizeof *sizes; k++) {
            for (size_t i = 0; i < sizes[k]; i++)
                b[i] = (uint8_t)(kind == 0 ? rnd() : kind == 1 ? 0 : kind == 2 ? (uint8_t)"abcabd  \n"[rnd() % 9] : kind == 3 ? (i & 1 ? 1 : i >> 3) + rnd() % 3 : i % 251);
            for (int l = 1; l <= 7; l += 2) {
                scheat_params_init(&p, l);
                snprintf(what, sizeof what, "synthetic kind %d, %zu bytes", kind, sizes[k]);
                roundtrip(b, sizes[k], &p, what);
            }
        }
    free(b);
}

/* Every implementation must produce exactly these archives, and read them */
static void test_vectors(void) {
    size_t n;
    const Vector *v = vectors(&n);
    CHECK(n > 50, "only %zu vectors", n);
    for (size_t i = 0; i < n; i++) {
        Blob b = sample(v[i].name);
        CHECK(b.n == v[i].size && same_hash(b.b, b.n, v[i].hash), "%s: the sample itself changed", v[i].name);
        scheat_params p;
        scheat_params_init(&p, v[i].level);
        uint8_t *c;
        size_t cn;
        const int e = scheat_compress_alloc(&c, &cn, b.b, b.n, &p);
        CHECK(!e, "%s", scheat_strerror(e));
        if (!e) {
            CHECK(cn == v[i].packed && same_hash(c, cn, v[i].packed_hash), "%s level %d: %zu bytes instead of %zu, or different ones", v[i].name, v[i].level, cn, v[i].packed);
            uint8_t *d;
            size_t dn;
            if (!strcmp(v[i].name, "generated")) for (int t = 1; t <= 8; t *= 2) { /* the number of threads divides the work */
                const scheat_dparams dp = { t, 0, 0 };
                const int r = scheat_decompress_alloc(&d, &dn, c, cn, &dp);
                CHECK(!r && dn == b.n && !memcmp(d, b.b, dn), "generated, %d threads: %s", t, scheat_strerror(r));
                if (!r) scheat_free(d);
            }
            scheat_free(c);
        }
        if (v[i].level == 3 || v[i].level == 7) {
            char name[80];
            snprintf(name, sizeof name, "%s.%d.scheat", v[i].name, v[i].level);
            Blob a = load("vectors", name);
            uint8_t *d;
            size_t dn;
            const int r = scheat_decompress_alloc(&d, &dn, a.b, a.n, NULL);
            CHECK(!r && dn == b.n && !memcmp(d, b.b, dn), "%s: %s", name, scheat_strerror(r));
            if (!r) scheat_free(d);
            free(a.b);
        }
        free(b.b);
    }
    /* small blocks of sorted text */
    static const char *const sorted[] = { "sorted.scheat", "sorted_small.scheat" };
    Blob text = load("samples", "english.txt");
    for (int i = 0; i < 2; i++) {
        Blob a = load("extra", sorted[i]);
        uint8_t *d;
        size_t dn;
        const int r = scheat_decompress_alloc(&d, &dn, a.b, a.n, NULL);
        CHECK(!r && dn == (i ? 20001 : text.n) && !memcmp(d, text.b, dn), "%s: %s", sorted[i], scheat_strerror(r));
        if (!r) scheat_free(d);
        free(a.b);
    }
    free(text.b);
    /* archives of earlier versions must stay readable */
    static const char *const old[] = { "program.exe", "3", "program.exe", "7", "mixed.bin", "7", "arm64.elf", "3", "machine.bin", "7", "copies.gz", "7",
                                       "mixed.bin", "6", "opcodes.bin", "9", "tables.bin", "7", "photo.bmp", "6" };
    for (size_t i = 0; i < sizeof old / sizeof *old; i += 2) {
        char name[80];
        snprintf(name, sizeof name, "%s.%s.scheat", old[i], old[i + 1]);
        Blob a = load("old", name), b = load("samples", old[i]);
        uint8_t *d;
        size_t dn;
        const int r = scheat_decompress_alloc(&d, &dn, a.b, a.n, NULL);
        CHECK(!r && dn == b.n && !memcmp(d, b.b, dn), "old/%s: %s", name, scheat_strerror(r));
        if (!r) scheat_free(d);
        free(a.b);
        free(b.b);
    }
}

/* Damaged archives must be refused - never crash, hang or return wrong data */
static void test_damage(void) {
    static const char *const names[] = { "office.zip", "document.pdf", "mixed.bin", "photo_prog.jpg", "chart.gif", "stereo24.wav", "program.exe", "mail.eml", "machine.bin", "opcodes.bin", "arm64.bin", "copies.gz", "generated" };
    int undetected = 0;
    for (size_t k = 0; k < sizeof names / sizeof *names; k++) {
        Blob b = sample(names[k]);
        const int large = !strcmp(names[k], "generated");
        for (int l = large ? 6 : 1; l <= 7; l += 3) {
            scheat_params p;
            scheat_params_init(&p, l);
            uint8_t *c, *d;
            size_t cn, dn;
            if (scheat_compress_alloc(&c, &cn, b.b, b.n, &p)) { CHECK(0, "compress"); continue; }
            uint8_t *t = malloc(cn + 1);
            scheat_dparams dp = { 2, b.n * 4 + 1000, 0 };
            const int rounds = strcmp(names[k], "copies.gz") && !large ? 25 : 10; /* slow */
            for (int r = 0; t && r < rounds; r++) {
                memcpy(t, c, cn);
                size_t tn = cn;
                if (r % 5 == 0) tn = rnd() % cn;
                else for (int f = r % 3; f >= 0; f--) t[rnd() % (r % 2 ? (cn < 300 ? cn : 300) : cn)] ^= (uint8_t)(1u << rnd() % 8);
                const int same = tn == cn && !memcmp(t, c, cn);
                const int e = scheat_decompress_alloc(&d, &dn, t, tn, &dp);
                if (!e) { undetected += !same && !(dn == b.n && !memcmp(d, b.b, dn)); scheat_free(d); }
                else CHECK(!same, "good data refused");
                checks++;
            }
            free(t);
            scheat_free(c);
        }
        free(b.b);
    }
    /* the side information of layer 5 is short: hit it, not the data */
    Blob z = load("extra", "copies.scheat");
    uint8_t *good, *d;
    size_t gn, dn;
    CHECK(!scheat_decompress_alloc(&good, &gn, z.b, z.n, NULL) && gn == 200004, "copies.scheat");
    for (int r = 0; r < 300; r++) {
        const size_t at = rnd() % 900;
        const uint8_t bit = (uint8_t)(1u << rnd() % 8);
        z.b[at] ^= bit;
        if (!scheat_decompress_alloc(&d, &dn, z.b, z.n, NULL)) {
            undetected += dn != gn || memcmp(d, good, dn);
            scheat_free(d);
        }
        z.b[at] ^= bit;
        checks++;
    }
    scheat_free(good);
    free(z.b);
    CHECK(!undetected, "%d damaged archives gave wrong data", undetected);
    /* crafted: 5 KB whose PNG would be rebuilt into a gigabyte although the frame holds 60 MB,
     * and streams that cost far more time than their size suggests */
    static const char *const crafted[] = { "oversized.scheat", "slow_gif.scheat", "slow_jpeg.scheat" };
    for (int k = 0; k < 6; k++) {
        Blob z = load("extra", crafted[k / 2]);
        uint8_t *d;
        size_t dn;
        scheat_dparams dp = { k % 2 ? 4 : 1, 0, 0 };
        const int e = scheat_decompress_alloc(&d, &dn, z.b, z.n, &dp);
        CHECK(e == SCHEAT_ERROR_CORRUPT, "%s: %s", crafted[k / 2], scheat_strerror(e));
        free(z.b);
    }
    /* arbitrary garbage behind a valid start */
    uint8_t g[400];
    for (int r = 0; r < 3000; r++) {
        for (size_t i = 0; i < sizeof g; i++) g[i] = (uint8_t)rnd();
        memcpy(g, "SCHT\x17", 5);
        g[5] = (uint8_t)(rnd() & 15);
        uint8_t *d;
        size_t dn;
        scheat_dparams dp = { 1, 1 << 20, 0 };
        const int e = scheat_decompress_alloc(&d, &dn, g, sizeof g, &dp);
        CHECK(e, "garbage accepted");
        if (!e) scheat_free(d);
    }
}

static void test_limits(void) {
    Blob b = load("samples", "english.txt");
    scheat_params p;
    scheat_params_init(&p, 7);
    uint8_t *c, *d;
    size_t cn, dn;
    CHECK(!scheat_compress_alloc(&c, &cn, b.b, b.n, &p), "compress");
    scheat_dparams dp = { 0, b.n - 1, 0 };
    CHECK(scheat_decompress_alloc(&d, &dn, c, cn, &dp) == SCHEAT_ERROR_LIMIT, "output limit");
    dp.max_output = b.n;
    dp.max_memory = 1 << 20;
    CHECK(scheat_decompress_alloc(&d, &dn, c, cn, &dp) == SCHEAT_ERROR_LIMIT, "memory limit");
    {   /* an absurd memory figure must not wrap around and slip through: rebuild the header with 2^44 MiB */
        uint8_t h[64], *big = malloc(cn + 64);
        size_t at = 6, k = 0;
        while (c[at++] & 128) {}
        while (c[at++] & 128) {}
        memcpy(h, c, at);
        k = at;
        for (int i = 0; i < 6; i++) h[k++] = 0x80;
        h[k++] = 0x04;
        while (c[at++] & 128) {}
        const uint64_t x = xxh64(h, k);
        h[k++] = (uint8_t)x;
        h[k++] = (uint8_t)(x >> 8);
        at += 2;
        if (big) {
            memcpy(big, h, k);
            memcpy(big + k, c + at, cn - at);
            const int e = scheat_decompress_alloc(&d, &dn, big, k + cn - at, &dp);
            CHECK(e == SCHEAT_ERROR_CORRUPT, "huge memory figure: %s", scheat_strerror(e));
            free(big);
        }
    }
    dp.max_memory = (uint64_t)1 << 30;
    CHECK(scheat_decompress_alloc(&d, &dn, c, cn, &dp) == SCHEAT_OK, "within the limits");
    scheat_free(d);
    scheat_free(c);
    /* 50 KB that unpack to 100 MB in two layers: the encoder must respect the decoder's limits */
    Blob z = load("extra", "nested.gz");
    scheat_params_init(&p, 2);
    roundtrip(z.b, z.n, &p, "nested.gz");
    free(z.b);
    scheat_params_init(&p, 7);
    /* small frames */
    p.frame_size = 65536;
    Blob m = load("samples", "mixed.bin");
    roundtrip(m.b, m.n, &p, "64 KB frames");
    free(m.b);
    free(b.b);
}

static void test_threads(void) {
    Blob b = load("samples", "mixed.bin");
    /* repeat with changes, so that there are several groups of every kind */
    const size_t n = b.n * 14;
    uint8_t *s = malloc(n);
    if (!s) return;
    for (size_t i = 0; i < n; i++) s[i] = (uint8_t)(b.b[i % b.n] ^ (i % 1021 == 0 ? (i >> 9) & 255 : 0));
    for (int l = 3; l <= 7; l += 2) {
        uint8_t *c[3] = { NULL, NULL, NULL }, *d;
        size_t cn[3] = { 0, 0, 0 }, dn;
        for (int t = 0; t < 3; t++) {
            scheat_params p;
            scheat_params_init(&p, l);
            p.threads = t == 0 ? 1 : t == 1 ? 3 : 8;
            CHECK(!scheat_compress_alloc(&c[t], &cn[t], s, n, &p), "compress");
        }
        CHECK(cn[0] == cn[1] && cn[0] == cn[2] && !memcmp(c[0], c[1], cn[0]) && !memcmp(c[0], c[2], cn[0]), "level %d: the number of threads changes the result", l);
        for (int t = 1; t <= 4; t += 3) {
            const scheat_dparams dp = { t, 0, 0 };
            const int e = scheat_decompress_alloc(&d, &dn, c[0], cn[0], &dp);
            CHECK(!e && dn == n && !memcmp(d, s, n), "level %d with %d threads: %s", l, t, scheat_strerror(e));
            if (!e) scheat_free(d);
        }
        for (int t = 0; t < 3; t++) scheat_free(c[t]);
    }
    free(s);
    free(b.b);
}

int main(int argc, char **argv) {
    static const struct { const char *name; void (*fn)(void); } groups[] = {
        { "api", test_api }, { "roundtrip", test_roundtrip }, { "vectors", test_vectors }, { "damage", test_damage }, { "limits", test_limits }, { "threads", test_threads } };
    for (size_t k = 0; k < sizeof groups / sizeof *groups; k++) {
        int run = argc < 2;
        for (int i = 1; i < argc; i++) run |= !strcmp(argv[i], groups[k].name);
        if (!run) continue;
        const int before = failures, c0 = checks;
        groups[k].fn();
        printf("%-10s %s (%d checks)\n", groups[k].name, failures == before ? "ok" : "FAILED", checks - c0);
        fflush(stdout);
    }
    return failures != 0;
}
