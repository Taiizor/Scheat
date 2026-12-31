/* scheat - command line tool.
 * Copyright (c) 2026 Taiizor. MIT License. */
#include "os.h"
#include "scheat.h"
#include "tar.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#define EXT ".scheat"

static struct {
    int level, threads, force, quiet, verbose, to_stdout, no_recompress, verify;
    const char *out, *dir;
    uint64_t memory, frame;
} opt = { SCHEAT_LEVEL_DEFAULT, 0, 0, 0, 0, 0, 0, -1, NULL, NULL, 0, 0 }; /* verify -1: automatic */

static const char HELP[] =
"Scheat " SCHEAT_VERSION_STRING " - lossless compression that looks inside your files\n"
"\n"
"Usage:\n"
"  scheat compress   [options] INPUT...     (or: c)  file(s) or directories -> .scheat\n"
"  scheat decompress [options] FILE...      (or: d, x)\n"
"  scheat test       [options] FILE...      (or: t)  check integrity, write nothing\n"
"  scheat list       FILE [NAME...]         (or: l)  contents of an archive\n"
"  scheat info       FILE...                (or: i)  sizes, level, memory needed\n"
"\n"
"Options:\n"
"  -0 ... -9              0: store, 1: fastest, 5: default, 9: smallest\n"
"  -o, --output PATH      output file\n"
"  -C, --directory DIR    extract into DIR (default: current directory)\n"
"  -c, --stdout           write to standard output\n"
"  -f, --force            overwrite existing files\n"
"  -T, --threads N        worker threads (default: one per CPU); never changes the result\n"
"      --verify           decompress and compare before writing (default for levels 1-5)\n"
"      --no-verify        do not\n"
"      --no-recompress    do not look inside PDF, ZIP/Office, PNG, JPEG, GIF, ...\n"
"      --memory SIZE      refuse archives that need more memory, e.g. 512M, 2G\n"
"      --frame-size SIZE  independent blocks of SIZE input bytes (max 1G)\n"
"  -q, --quiet            only report errors\n"
"  -v, --verbose          list files as they are processed\n"
"  -h, --help             this text\n"
"  -V, --version          version\n"
"\n"
"A single file becomes FILE.scheat. Several inputs or a directory become an\n"
"archive (use -o to name it). Without a FILE, or with -, data flows from\n"
"standard input to standard output. Inputs are never deleted.\n"
"\n"
"https://github.com/Taiizor/Scheat\n";

static int fail(const char *name, const char *what) {
    fprintf(stderr, "scheat: %s%s%s\n", name ? name : "", name ? ": " : "", what);
    return 0;
}
static void human(char *o, size_t cap, uint64_t v) {
    static const char *const unit[] = { "B", "KiB", "MiB", "GiB", "TiB" };
    double d = (double)v;
    int k = 0;
    while (d >= 1024 && k < 4) { d /= 1024; k++; }
    snprintf(o, cap, k ? "%.1f %s" : "%.0f %s", d, unit[k]);
}

/* ---------- output: a temporary file that only appears under its name when complete ---------- */
typedef struct { FILE *f; char *tmp; const char *name; uint64_t n; } Out;
static int out_open(Out *o, const char *name) {
    memset(o, 0, sizeof *o);
    o->name = name;
    if (!name) {
        if (os_is_terminal(stdout) && !opt.force) return fail(NULL, "refusing to write binary data to a terminal (use -o or redirect)");
        o->f = stdout;
        return 1;
    }
    OsStat s;
    if (os_stat(name, &s, 1)) {
        if (s.type != OS_FILE) return fail(name, "exists and is not a regular file");
        if (!opt.force) return fail(name, "already exists (use --force to overwrite)");
    }
    const size_t n = strlen(name);
    if (!(o->tmp = malloc(n + 16))) return fail(NULL, "out of memory");
    for (int i = 0; i < 100 && !o->f; i++) {
        snprintf(o->tmp, n + 16, "%s.part%d", name, i);
        o->f = os_create_new(o->tmp);
    }
    if (o->f) return 1;
    free(o->tmp);
    o->tmp = NULL;
    return fail(name, "cannot be created");
}
static int out_write(void *ctx, const void *p, size_t n) {
    Out *o = ctx;
    if (n && fwrite(p, 1, n, o->f) != n) return fail(o->name, "write error (disk full?)");
    o->n += n;
    return 1;
}
static int out_close(Out *o, int ok) {
    if (!o->f) return 0;
    if (!o->tmp) return fflush(o->f) ? fail(NULL, "write error") : ok;
    if (fclose(o->f) && ok) ok = fail(o->name, "write error (disk full?)");
    if (ok && !os_replace(o->tmp, o->name)) ok = fail(o->name, "cannot be renamed into place");
    if (!ok) os_remove(o->tmp);
    free(o->tmp);
    return ok;
}

/* ---------- compression ---------- */
typedef struct { Out *out; uint8_t *buf; size_t n, cap; uint64_t in, total; int flags, frames, shown; double t0; } Packer;

static void progress(const char *verb, uint64_t done, uint64_t total, int *shown, double t0) {
    if (opt.quiet || opt.verbose || !os_is_terminal(stderr)) return;
    const double t = os_now() - t0;
    if (t < 0.7) return;
    char a[32], s[32];
    human(a, sizeof a, done);
    human(s, sizeof s, (uint64_t)((double)done / t));
    if (total) fprintf(stderr, "\r%s: %3d%%  %s  %s/s   ", verb, (int)(done * 100 / total), a, s);
    else fprintf(stderr, "\r%s: %s  %s/s   ", verb, a, s);
    fflush(stderr);
    *shown = 1;
}
static void progress_end(int shown) { if (shown) fprintf(stderr, "\r%60s\r", ""); }

static int pack_flush(Packer *p) {
    if (!p->n && p->frames) return 1;
    scheat_params prm;
    scheat_params_init(&prm, opt.level);
    prm.threads = opt.threads;
    prm.no_recompress = opt.no_recompress;
    uint8_t *o;
    size_t n;
    int s = scheat_compress_frame(&o, &n, p->buf, p->n, &prm, p->flags);
    if (s) return fail(NULL, scheat_strerror(s));
    if (opt.verify > 0 || (opt.verify < 0 && opt.level <= 5)) { /* cheap where decompression is fast */
        uint8_t *r;
        size_t rn;
        scheat_dparams d = { opt.threads, 0, 0 };
        s = scheat_decompress_alloc(&r, &rn, o, n, &d);
        const int same = !s && rn == p->n && !memcmp(r, p->buf, rn);
        if (!s) scheat_free(r);
        if (!same) { scheat_free(o); return fail(NULL, "verification failed - please report this as a bug"); }
    }
    const int ok = out_write(p->out, o, n);
    scheat_free(o);
    p->in += p->n;
    p->n = 0;
    p->frames++;
    progress("compressing", p->in, p->total, &p->shown, p->t0);
    return ok;
}
static int pack_write(void *ctx, const void *d, size_t n) {
    Packer *p = ctx;
    const uint8_t *s = d;
    while (n) {
        if (p->n == p->cap) {
            /* grow up to the frame size, so that small inputs stay small in memory */
            const size_t max = opt.frame ? (size_t)opt.frame : scheat_default_frame_size(opt.level);
            if (p->cap >= max) { if (!pack_flush(p)) return 0; }
            else {
                size_t c = p->cap ? p->cap * 2 : 1 << 20;
                if (c > max) c = max;
                uint8_t *q = realloc(p->buf, c);
                if (!q) return fail(NULL, "out of memory");
                p->buf = q;
                p->cap = c;
            }
        }
        const size_t k = p->cap - p->n < n ? p->cap - p->n : n;
        memcpy(p->buf + p->n, s, k);
        p->n += k; s += k; n -= k;
    }
    return 1;
}
static int read_all(FILE *f, const char *name, int (*sink)(void *, const void *, size_t), void *ctx) {
    static uint8_t buf[1 << 18];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) if (!sink(ctx, buf, n)) return 0;
    return ferror(f) ? fail(name, "read error") : 1;
}
static void report(const char *in, const char *out, uint64_t a, uint64_t b, double t) {
    if (opt.quiet) return;
    char x[32], y[32], z[32];
    human(x, sizeof x, a);
    human(y, sizeof y, b);
    human(z, sizeof z, t > 0 ? (uint64_t)((double)a / t) : 0);
    fprintf(stderr, "%s -> %s: %s -> %s (%.1f%%), %.2f s, %s/s\n", in, out ? out : "stdout", x, y, a ? 100.0 * (double)b / (double)a : 0.0, t, z);
}
static char *with_ext(const char *name) {
    size_t n = strlen(name);
    while (n > 1 && (name[n - 1] == '/' || name[n - 1] == '\\')) n--;
    char *o = malloc(n + sizeof EXT);
    if (o) { memcpy(o, name, n); memcpy(o + n, EXT, sizeof EXT); }
    return o;
}
static int compress(char **in, int n) {
    Out out;
    Packer p;
    memset(&p, 0, sizeof p);
    p.t0 = os_now();
    const int from_stdin = !n || (n == 1 && !strcmp(in[0], "-"));
    int archive = n > 1;
    OsStat st = { 0, 0, 0, 0, 0 };
    if (!from_stdin && n == 1) {
        if (!os_stat(in[0], &st, 1)) return fail(in[0], "not found");
        archive = st.type == OS_DIR;
        if (st.type == OS_OTHER) return fail(in[0], "not a regular file");
        p.total = archive ? 0 : st.size;
    }
    char *name = NULL;
    if (opt.out) name = (char *)opt.out;
    else if (!from_stdin && !opt.to_stdout) {
        if (n > 1) return fail(NULL, "several inputs: name the archive with -o");
        const size_t l = strlen(in[0]);
        if (!strcmp(in[0], ".") || !strcmp(in[0], "..") || (l > 2 && !strcmp(in[0] + l - 3, "/.."))) return fail(NULL, "name the archive with -o");
        if (!(name = with_ext(in[0]))) return fail(NULL, "out of memory");
    }
    int ok = 1;
    if (!out_open(&out, name)) return 0;
    p.out = &out;
    if (archive) {
        TarWriter w = { pack_write, &p, opt.verbose, 0, 0, 0 };
        p.flags = SCHEAT_FLAG_ARCHIVE;
        for (int i = 0; ok && i < n; i++) {
            OsStat s;
            ok = os_stat(in[i], &s, 0) ? tar_add(&w, in[i]) : fail(in[i], "not found");
        }
        ok = ok && tar_finish(&w) && pack_flush(&p);
        if (ok && w.warnings) { fprintf(stderr, "scheat: %d item(s) could not be added\n", w.warnings); ok = out_close(&out, 1) & 0; out.f = NULL; }
    } else if (from_stdin) ok = read_all(stdin, "standard input", pack_write, &p) && pack_flush(&p);
    else {
        FILE *f = os_open(in[0], "rb");
        ok = f ? read_all(f, in[0], pack_write, &p) && pack_flush(&p) : fail(in[0], "cannot be opened");
        if (f) fclose(f);
    }
    free(p.buf);
    progress_end(p.shown);
    if (out.f) ok = out_close(&out, ok);
    if (ok) report(from_stdin ? "stdin" : in[0], name, p.in, out.n, os_now() - p.t0);
    if (name != opt.out) free(name);
    return ok;
}

static uint64_t memory_limit(void) { return opt.memory ? opt.memory : os_total_memory(); } /* 0: unknown */
/* ---------- decompression ---------- */
enum { M_EXTRACT, M_TEST, M_LIST, M_INFO };
/* Next frame of f. 1: ok, 0: error reported, -1: end of input */
static int next_frame(FILE *f, const char *name, uint8_t **buf, size_t *cap, scheat_info *info, uint64_t at) {
    uint8_t h[SCHEAT_HEADER_MAX];
    size_t have = 0;
    int s = SCHEAT_ERROR_TRUNCATED;
    while (s == SCHEAT_ERROR_TRUNCATED && have < sizeof h) { /* byte by byte: stay in step with pipes */
        const int c = getc(f);
        if (c == EOF) break;
        h[have++] = (uint8_t)c;
        s = scheat_frame_info(info, h, have);
    }
    if (!have) return ferror(f) ? fail(name, "read error") : at ? -1 : fail(name, "empty file");
    if (s) return fail(name, at && s == SCHEAT_ERROR_FORMAT ? "unknown data after the end" : scheat_strerror(s));
    const uint64_t limit = memory_limit();
    if (limit && info->memory > limit) {
        char a[32], b[32], m[160];
        human(a, sizeof a, info->memory);
        human(b, sizeof b, limit);
        snprintf(m, sizeof m, "needs about %s of memory, the limit is %s (see --memory)", a, b);
        return fail(name, m);
    }
    if (info->frame_size < have || info->frame_size > SCHEAT_FRAME_MAX + (1u << 20)) return fail(name, scheat_strerror(SCHEAT_ERROR_CORRUPT));
    if (*cap < info->frame_size) {
        free(*buf);
        *buf = malloc(*cap = (size_t)info->frame_size);
        if (!*buf) { *cap = 0; return fail(NULL, "out of memory"); }
    }
    memcpy(*buf, h, have);
    const size_t want = (size_t)info->frame_size - have;
    if (fread(*buf + have, 1, want, f) != want) return fail(name, ferror(f) ? "read error" : scheat_strerror(SCHEAT_ERROR_TRUNCATED));
    return 1;
}
static char *without_ext(const char *name) {
    const size_t n = strlen(name), e = sizeof EXT - 1;
    if (n <= e || strcmp(name + n - e, EXT)) return NULL;
    char *o = malloc(n);
    if (o) { memcpy(o, name, n - e); o[n - e] = 0; }
    return o;
}
static int unpack(const char *in, int mode, char **only, int nonly) {
    const int from_stdin = !in || !strcmp(in, "-");
    const char *shown_name = from_stdin ? "standard input" : in;
    FILE *f = from_stdin ? stdin : os_open(in, "rb");
    if (!f) return fail(in, "cannot be opened");
    OsStat st = { 0, 0, 0, 0, 0 };
    if (!from_stdin) os_stat(in, &st, 1);
    uint8_t *buf = NULL;
    size_t cap = 0;
    uint64_t at = 0, total = 0, frames = 0, files = 0, memory = 0;
    int ok = 1, r, shown = 0, archive = 0, level = 0;
    char *name = NULL;
    Out out = { NULL, NULL, NULL, 0 };
    TarReader *tar = NULL;
    scheat_info info;
    const double t0 = os_now();
    while (ok && (r = next_frame(f, shown_name, &buf, &cap, &info, at)) >= 0) {
        if (!r) { ok = 0; break; }
        if (!at) {
            archive = info.flags & SCHEAT_FLAG_ARCHIVE;
            level = info.level;
            if (mode == M_LIST && !archive) { ok = fail(shown_name, "is a single compressed file, not an archive (try: scheat info)"); break; }
            if (archive && (mode == M_LIST || (mode == M_EXTRACT && !opt.to_stdout && !opt.out))) {
                const int fl = (mode == M_LIST ? TAR_LIST : 0) | (opt.verbose ? TAR_VERBOSE : 0) | (opt.force ? TAR_OVERWRITE : 0);
                if (!(tar = tar_open(opt.dir, fl, only, nonly))) { ok = fail(NULL, "out of memory"); break; }
            } else if (mode == M_EXTRACT) {
                if (nonly) { ok = fail(shown_name, "names can only be selected from archives"); break; }
                if (opt.out) name = (char *)opt.out;
                else if (!from_stdin && !opt.to_stdout && !(name = without_ext(in))) { ok = fail(in, "does not end in " EXT ": name the output with -o"); break; }
                if (!out_open(&out, name)) { ok = 0; break; }
            }
        }
        at += info.frame_size;
        total += info.content_size;
        if (info.memory > memory) memory = info.memory;
        frames++;
        if (mode == M_INFO) continue;
        scheat_dparams d = { opt.threads, info.content_size, memory_limit() };
        uint8_t *o;
        size_t n;
        const int s = scheat_decompress_alloc(&o, &n, buf, (size_t)info.frame_size, &d);
        if (s) { ok = fail(shown_name, scheat_strerror(s)); break; }
        if (tar) ok = tar_feed(tar, o, n);
        else if (out.f) ok = out_write(&out, o, n);
        scheat_free(o);
        progress(mode == M_TEST ? "testing" : "decompressing", at, st.size, &shown, t0);
    }
    progress_end(shown);
    if (tar) { uint64_t bytes; ok = tar_close(tar, &files, &bytes) & ok; }
    if (out.f) ok = out_close(&out, ok);
    if (ok && mode == M_INFO) {
        char a[32], b[32], m[32];
        human(a, sizeof a, at);
        human(b, sizeof b, total);
        human(m, sizeof m, memory);
        printf("%s: %s, level %d, %llu frame(s), %s -> %s (%.1f%%), about %s to decompress\n", shown_name, archive ? "archive" : "single file", level,
               (unsigned long long)frames, b, a, total ? 100.0 * (double)at / (double)total : 0.0, m);
    } else if (ok && !opt.quiet && mode != M_LIST) {
        const double t = os_now() - t0;
        char b[32], s[32], fc[64] = "";
        human(b, sizeof b, total);
        human(s, sizeof s, t > 0 ? (uint64_t)((double)total / t) : 0);
        if (tar) snprintf(fc, sizeof fc, "%llu file(s), ", (unsigned long long)files);
        fprintf(stderr, "%s: %s%s%s, %.2f s, %s/s\n", shown_name, mode == M_TEST ? "ok, " : "", fc, b, t, s);
    }
    if (name && name != opt.out) free(name);
    free(buf);
    if (!from_stdin) fclose(f);
    return ok;
}

/* ---------- arguments ---------- */
static int parse_size(const char *s, uint64_t *v) {
    char *e;
    errno = 0;
    const unsigned long long n = strtoull(s, &e, 10);
    int sh = 0;
    if (*e == 'k' || *e == 'K') sh = 10;
    else if (*e == 'm' || *e == 'M') sh = 20;
    else if (*e == 'g' || *e == 'G') sh = 30;
    if (sh) e++;
    if (*e == 'i' && e[1] == 'B') e += 2;
    else if (*e == 'B') e++;
    if (e == s || *e || errno || *s == '-' || !n || n > ~0ull >> sh) return 0;
    *v = (uint64_t)n << sh;
    return 1;
}
static int usage(const char *what, const char *arg) {
    fprintf(stderr, "scheat: %s%s%s\nTry: scheat --help\n", what, arg ? " " : "", arg ? arg : "");
    return 2;
}
int main(int argc, char **argv) {
    static const struct { const char *name; char id; } longs[] = {
        { "output", 'o' }, { "directory", 'C' }, { "stdout", 'c' }, { "force", 'f' }, { "threads", 'T' }, { "verify", 1 }, { "no-recompress", 2 }, { "no-verify", 6 },
        { "memory", 3 }, { "frame-size", 4 }, { "quiet", 'q' }, { "verbose", 'v' }, { "help", 'h' }, { "version", 'V' }, { "level", 5 } };
    argv = os_utf8_args(&argc, argv);
    os_binary_stdio();
    char **pos = calloc((size_t)argc + 1, sizeof *pos);
    int n = 0, only_names = 0;
    if (!pos) return 1;
    for (int i = 1; i < argc; i++) {
        char *a = argv[i];
        if (only_names || a[0] != '-' || !a[1]) { pos[n++] = a; continue; }
        if (!strcmp(a, "--")) { only_names = 1; continue; }
        char ids[2] = { 0, 0 };
        const char *val = NULL, *s;
        if (a[1] == '-') {
            char *eq = strchr(a, '=');
            const size_t l = eq ? (size_t)(eq - a) - 2 : strlen(a) - 2;
            for (size_t k = 0; k < sizeof longs / sizeof *longs; k++) if (strlen(longs[k].name) == l && !strncmp(longs[k].name, a + 2, l)) ids[0] = longs[k].id;
            if (!ids[0]) return usage("unknown option", a);
            if (eq) val = eq + 1;
            s = ids;
        } else s = a + 1;
        for (; *s; s++) {
            const char c = *s;
            if (c >= '0' && c <= '9') { opt.level = c - '0'; continue; }
            if (c == 'o' || c == 'C' || c == 'T' || c == 3 || c == 4 || c == 5) {
                if (!val) {
                    if (s != ids && s[1]) { val = s + 1; s = "x"; }
                    else if (i + 1 < argc) val = argv[++i];
                    else return usage("missing value for", a);
                }
                uint64_t v = 0;
                if (c == 'o') opt.out = val;
                else if (c == 'C') opt.dir = val;
                else if (c == 5) { if (val[0] < '0' || val[0] > '9' || val[1]) return usage("the level must be 0 to 9, not", val); opt.level = val[0] - '0'; }
                else if (!parse_size(val, &v)) return usage("invalid number:", val);
                else if (c == 'T') { if (v > SCHEAT_MAX_THREADS) return usage("too many threads:", val); opt.threads = (int)v; }
                else if (c == 3) opt.memory = v;
                else { if (v < 65536 || v > SCHEAT_FRAME_MAX) return usage("the frame size must be 64K to 1G, not", val); opt.frame = v; }
                break;
            }
            if (val) return usage("option takes no value:", a);
            if (c == 'c') opt.to_stdout = 1;
            else if (c == 'f') opt.force = 1;
            else if (c == 'q') opt.quiet = 1;
            else if (c == 'v') opt.verbose = 1;
            else if (c == 1) opt.verify = 1;
            else if (c == 2) opt.no_recompress = 1;
            else if (c == 6) opt.verify = 0;
            else if (c == 'h') { fputs(HELP, stdout); return 0; }
            else if (c == 'V') { printf("scheat %s\n", scheat_version()); return 0; }
            else return usage("unknown option", a);
        }
    }
    if (!n) { fputs(HELP, stderr); return 2; }
    if (opt.out && !strcmp(opt.out, "-")) { opt.out = NULL; opt.to_stdout = 1; }
    static const struct { const char *name; char s, s2; } cmds[] = { { "compress", 'c', 0 }, { "decompress", 'd', 'x' }, { "test", 't', 0 }, { "list", 'l', 0 }, { "info", 'i', 0 } };
    int cmd = -1, ok = 1;
    for (int k = 0; k < 5; k++) if (!strcmp(pos[0], cmds[k].name) || (!pos[0][1] && (pos[0][0] == cmds[k].s || (cmds[k].s2 && pos[0][0] == cmds[k].s2)))) cmd = k;
    if (cmd < 0) return usage("unknown command:", pos[0]);
    char **in = pos + 1;
    n--;
    if (cmd == 0) ok = compress(in, n);
    else if (cmd == 3) ok = n ? unpack(in[0], M_LIST, in + 1, n - 1) : unpack(NULL, M_LIST, NULL, 0);
    else {
        const int mode = cmd == 1 ? M_EXTRACT : cmd == 2 ? M_TEST : M_INFO;
        if (opt.out && n > 1) return usage("-o needs a single input", NULL);
        if (!n) ok = unpack(NULL, mode, NULL, 0);
        for (int i = 0; i < n; i++) ok = unpack(in[i], mode, NULL, 0) & ok;
    }
    free(pos);
    return ok ? 0 : 1;
}
