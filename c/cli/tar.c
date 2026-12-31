/* Tar streams (POSIX ustar with pax extensions; also reads GNU long names).
 * Copyright (c) 2026 Taiizor. MIT License. */
#include "tar.h"
#include "os.h"
#include <stdlib.h>
#include <string.h>

#define BLOCK 512
#define NAME_CAP 4096

/* ---------- writing ---------- */
typedef struct { char *disk, *name; const char *ext; OsStat st; } Entry;
typedef struct { Entry *e; size_t n, cap; } Entries;
static Entries pending;                         /* collected by tar_add, written by tar_finish */

static char *dup_str(const char *s) {
    const size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}
static char *join(const char *a, const char *b) {
    const size_t n = strlen(a), m = strlen(b);
    char *p = malloc(n + m + 2);
    if (!p) return NULL;
    memcpy(p, a, n);
    size_t k = n;
    if (n && a[n - 1] != '/') p[k++] = '/';
    memcpy(p + k, b, m + 1);
    return p;
}
/* Name inside the archive: relative, forward slashes, no "." or ".." */
static char *archive_name(const char *path) {
    char *o = malloc(strlen(path) + 1);
    if (!o) return NULL;
    size_t n = 0;
#if defined(_WIN32)
    if (path[0] && path[1] == ':') path += 2;
#endif
    while (*path) {
        while (*path == '/'
#if defined(_WIN32)
               || *path == '\\'
#endif
        ) path++;
        const char *q = path;
        while (*q && *q != '/'
#if defined(_WIN32)
               && *q != '\\'
#endif
        ) q++;
        const size_t l = (size_t)(q - path);
        if (l && !(l == 1 && path[0] == '.') && !(l == 2 && path[0] == '.' && path[1] == '.')) {
            if (n) o[n++] = '/';
            memcpy(o + n, path, l);
            n += l;
        }
        path = q;
    }
    o[n] = 0;
    return o;
}
static int collect(TarWriter *w, char *disk, char *name, int depth) {
    OsStat st;
    if (!disk || !name) { fprintf(stderr, "scheat: out of memory\n"); free(disk); free(name); return 0; }
    if (!os_stat(disk, &st, 0)) { fprintf(stderr, "scheat: %s: cannot be read\n", disk); w->warnings++; free(disk); free(name); return 1; }
    if (st.type == OS_OTHER || depth > 200) { fprintf(stderr, "scheat: %s: skipped (not a regular file)\n", disk); w->warnings++; free(disk); free(name); return 1; }
    if (*name) {
        if (pending.n == pending.cap) {
            Entry *q = realloc(pending.e, (pending.cap = pending.cap * 2 + 64) * sizeof *q);
            if (!q) { fprintf(stderr, "scheat: out of memory\n"); free(disk); free(name); return 0; }
            pending.e = q;
        }
        Entry *x = &pending.e[pending.n++];
        x->disk = dup_str(disk);
        x->name = dup_str(name);
        x->st = st;
        if (!x->disk || !x->name) { fprintf(stderr, "scheat: out of memory\n"); free(disk); free(name); return 0; }
        const char *base = strrchr(x->name, '/'), *dot = strrchr(base ? base : x->name, '.');
        x->ext = dot ? dot : "";
    }
    int ok = 1;
    if (st.type == OS_DIR) {
        size_t n;
        char **l = os_list(disk, &n);
        if (!l) { fprintf(stderr, "scheat: %s: cannot be read\n", disk); w->warnings++; }
        else {
            for (size_t i = 0; ok && i < n; i++) ok = collect(w, join(disk, l[i]), *name ? join(name, l[i]) : dup_str(l[i]), depth + 1);
            os_free_list(l, n);
        }
    }
    free(disk);
    free(name);
    return ok;
}
int tar_add(TarWriter *w, const char *path) { return collect(w, dup_str(path), archive_name(path), 0); }

static void octal(char *p, int width, uint64_t v) { /* width includes the terminating NUL */
    p[--width] = 0;
    while (width--) { p[width] = (char)('0' + (v & 7)); v >>= 3; }
}
static int put_header(TarWriter *w, const char *name, char type, uint64_t size, int64_t mtime, unsigned mode, const char *link) {
    char h[BLOCK] = { 0 };
    const size_t n = strlen(name);
    if (n <= 100) memcpy(h, name, n);
    else { /* split at a slash if possible; a pax header has the full name anyway */
        const char *s = name + n - 101;
        while (*s && *s != '/') s++;
        if (*s && s > name && s - name <= 155) { memcpy(h, s + 1, strlen(s + 1)); memcpy(h + 345, name, (size_t)(s - name)); }
        else memcpy(h, name, 100);
    }
    octal(h + 100, 8, mode);
    octal(h + 108, 8, 0);
    octal(h + 116, 8, 0);
    octal(h + 124, 12, size >> 33 ? 0 : size);
    octal(h + 136, 12, mtime > 0 ? (uint64_t)mtime : 0);
    memset(h + 148, ' ', 8);
    h[156] = type;
    if (link) memcpy(h + 157, link, strlen(link) < 100 ? strlen(link) : 100);
    memcpy(h + 257, "ustar\0" "00", 8);
    unsigned sum = 0;
    for (int i = 0; i < BLOCK; i++) sum += (unsigned char)h[i];
    octal(h + 148, 7, sum);
    h[155] = ' ';
    return w->write(w->ctx, h, BLOCK);
}
static size_t pax_record(char *o, const char *key, const char *val) { /* "len key=value\n" */
    const size_t body = strlen(key) + strlen(val) + 3;
    size_t len = body + 1;
    char num[24];
    for (;;) { snprintf(num, sizeof num, "%zu", len); if (strlen(num) + body == len) break; len = strlen(num) + body; }
    return (size_t)sprintf(o, "%s %s=%s\n", num, key, val);
}
static int pad(TarWriter *w, uint64_t size) {
    static const char zero[BLOCK];
    const size_t r = (size_t)(size % BLOCK);
    return !r || w->write(w->ctx, zero, BLOCK - r);
}
static int put_entry(TarWriter *w, const Entry *x) {
    char link[NAME_CAP];
    if (x->st.type == OS_LINK) {
        const int n = os_readlink(x->disk, link, sizeof link - 1);
        if (n < 0) { fprintf(stderr, "scheat: %s: skipped (unreadable link)\n", x->disk); w->warnings++; return 1; }
        link[n] = 0;
    }
    const int dir = x->st.type == OS_DIR, file = x->st.type == OS_FILE;
    char *name = malloc(strlen(x->name) + 2);
    if (!name) { fprintf(stderr, "scheat: out of memory\n"); return 0; }
    strcpy(name, x->name);
    if (dir) strcat(name, "/");
    FILE *f = NULL;
    int ok = 0;
    if (file && !(f = os_open(x->disk, "rb"))) { fprintf(stderr, "scheat: %s: cannot be opened\n", x->disk); w->warnings++; free(name); return 1; }
    const uint64_t size = file ? x->st.size : 0;
    const int long_link = x->st.type == OS_LINK && strlen(link) > 100;
    if (strlen(name) > 100 || long_link || size >> 33) {
        char *p = malloc(strlen(name) + sizeof link + 200), num[24];
        if (!p) { fprintf(stderr, "scheat: out of memory\n"); goto done; }
        size_t n = strlen(name) > 100 ? pax_record(p, "path", name) : 0;
        if (long_link) n += pax_record(p + n, "linkpath", link);
        if (size >> 33) { snprintf(num, sizeof num, "%llu", (unsigned long long)size); n += pax_record(p + n, "size", num); }
        const int r = put_header(w, "././@PaxHeader", 'x', n, x->st.mtime, 0644, NULL) && w->write(w->ctx, p, n) && pad(w, n);
        free(p);
        if (!r) goto done;
    }
    if (!put_header(w, name, dir ? '5' : file ? '0' : '2', size, x->st.mtime, x->st.mode, file || dir ? NULL : link)) goto done;
    if (file) {
        static char buf[1 << 16];
        uint64_t left = size;
        while (left) {
            const size_t want = left < sizeof buf ? (size_t)left : sizeof buf, got = fread(buf, 1, want, f);
            if (!got) break;
            if (!w->write(w->ctx, buf, got)) goto done;
            left -= got;
        }
        if (left) { /* the file shrank while we were reading: keep the archive valid */
            fprintf(stderr, "scheat: %s: changed while reading, padded with zeros\n", x->disk);
            w->warnings++;
            memset(buf, 0, sizeof buf);
            while (left) { const size_t k = left < sizeof buf ? (size_t)left : sizeof buf; if (!w->write(w->ctx, buf, k)) goto done; left -= k; }
        }
        if (!pad(w, size)) goto done;
        w->files++;
        w->bytes += size;
    }
    if (w->verbose) fprintf(stderr, "%s\n", name);
    ok = 1;
done:
    if (f) fclose(f);
    free(name);
    return ok;
}
/* Directories first, then files grouped by extension: similar data ends up together */
static int by_kind(const void *a, const void *b) {
    const Entry *x = a, *y = b;
    const int dx = x->st.type != OS_DIR, dy = y->st.type != OS_DIR;
    if (dx != dy) return dx - dy;
    if (dx) { const int c = strcmp(x->ext, y->ext); if (c) return c; }
    return strcmp(x->name, y->name);
}
int tar_finish(TarWriter *w) {
    static const char zero[2 * BLOCK];
    int ok = 1;
    if (pending.n) qsort(pending.e, pending.n, sizeof *pending.e, by_kind);
    for (size_t i = 0; i < pending.n; i++) {
        if (ok) ok = put_entry(w, &pending.e[i]);
        free(pending.e[i].disk);
        free(pending.e[i].name);
    }
    free(pending.e);
    memset(&pending, 0, sizeof pending);
    return ok && w->write(w->ctx, zero, sizeof zero);
}

/* ---------- reading ---------- */
typedef struct { char *path, *target; unsigned mode; int64_t mtime; int link; } Later;
struct TarReader {
    char *dir;
    int flags, state;                           /* 0 header, 1 content, 2 metadata, 3 end */
    char **only;
    int nonly;
    uint8_t hdr[BLOCK];
    size_t have;
    uint64_t left, padding, pax_size;
    int has_size;
    char *meta;                                 /* pax or GNU record being read */
    size_t meta_n, meta_cap;
    char meta_type;
    char *path, *link;                          /* overrides for the next entry */
    int64_t mtime;
    int has_mtime;
    FILE *f;
    char *cur;
    unsigned mode;
    int64_t cur_mtime;
    Later *later;                               /* links and directory times: applied at the end */
    size_t nlater, clater;
    uint64_t files, bytes;
    int failed, warned;
};

TarReader *tar_open(const char *dir, int flags, char **only, int nonly) {
    TarReader *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->dir = dup_str(dir && *dir ? dir : ".");
    r->flags = flags;
    r->only = only;
    r->nonly = nonly;
    if (!r->dir) { free(r); return NULL; }
    return r;
}
static int fatal(TarReader *r, const char *name, const char *what) {
    fprintf(stderr, "scheat: %s%s%s\n", name ? name : "", name ? ": " : "", what);
    r->failed = 1;
    return 0;
}
static void warn(TarReader *r, const char *name, const char *what) {
    fprintf(stderr, "scheat: %s: %s\n", name, what);
    r->warned = 1;
}
/* An archive must never write outside the destination directory */
static int safe_name(const char *s) {
    if (!*s || *s == '/' || *s == '\\') return 0;
    for (const char *p = s; *p;) {
        const char *q = p;
        while (*q && *q != '/') {
            if ((unsigned char)*q < 32) return 0;
#if defined(_WIN32)
            if (strchr("\\:*?\"<>|", *q)) return 0;
#endif
            q++;
        }
        const size_t l = (size_t)(q - p);
        if (l == 2 && p[0] == '.' && p[1] == '.') return 0;
#if defined(_WIN32)
        if (l && (p[l - 1] == '.' || p[l - 1] == ' ') && !(l == 1)) return 0;
        if (l >= 3) {
            static const char *const dev[] = { "CON", "PRN", "AUX", "NUL", "COM", "LPT" };
            for (int i = 0; i < 6; i++) {
                const size_t dl = i < 4 ? 3 : 4;
                if (l >= dl && !_strnicmp(p, dev[i], 3) && (l == dl || p[dl] == '.') && (i < 4 || (p[3] >= '0' && p[3] <= '9'))) return 0;
            }
        }
#endif
        p = *q ? q + 1 : q;
    }
    return 1;
}
/* Links may only point to places inside the archive */
static int safe_link(const char *name, const char *target) {
    int depth = 0;
    if (!*target || *target == '/' || strchr(target, '\\') || strchr(target, ':')) return 0;
    for (const char *p = name; *p; p++) depth += *p == '/';
    for (const char *p = target; *p;) {
        const char *q = p;
        while (*q && *q != '/') q++;
        const size_t l = (size_t)(q - p);
        if (l == 2 && p[0] == '.' && p[1] == '.') { if (--depth < 0) return 0; }
        else if (l && !(l == 1 && p[0] == '.')) depth++;
        p = *q ? q + 1 : q;
    }
    return 1;
}
/* Create the parent directories of path. Links on the way are refused by os_mkdir. */
static int make_parents(TarReader *r, char *path) {
    if (!os_mkdir(r->dir)) {
        OsStat s;
        if (!os_stat(r->dir, &s, 1) || s.type != OS_DIR) return 0; /* the destination itself may be a link */
    }
    for (char *p = path + strlen(r->dir) + 1; (p = strchr(p, '/')) != NULL; p++) {
        *p = 0;
        const int ok = os_mkdir(path);
        *p = '/';
        if (!ok) return 0;
    }
    return 1;
}
static uint64_t number(const uint8_t *p, int n) {
    uint64_t v = 0;
    if (p[0] & 128) { /* GNU binary numbers */
        v = p[0] & 127;
        for (int i = 1; i < n; i++) v = v << 8 | p[i];
        return v;
    }
    int i = 0;
    while (i < n && p[i] == ' ') i++;
    for (; i < n && p[i] >= '0' && p[i] <= '7'; i++) v = v << 3 | (uint64_t)(p[i] - '0');
    return v;
}
static int add_later(TarReader *r, const char *path, const char *target, unsigned mode, int64_t mtime) {
    if (r->nlater == r->clater) {
        Later *q = realloc(r->later, (r->clater = r->clater * 2 + 32) * sizeof *q);
        if (!q) return 0;
        r->later = q;
    }
    Later *l = &r->later[r->nlater];
    l->path = dup_str(path);
    l->target = target ? dup_str(target) : NULL;
    l->mode = mode;
    l->mtime = mtime;
    l->link = target != NULL;
    if (!l->path || (target && !l->target)) { free(l->path); free(l->target); return 0; }
    r->nlater++;
    return 1;
}
static int wanted(const TarReader *r, const char *name) {
    if (!r->nonly) return 1;
    for (int i = 0; i < r->nonly; i++) {
        size_t l = strlen(r->only[i]);
        while (l && r->only[i][l - 1] == '/') l--;
        if (!strncmp(name, r->only[i], l) && (!name[l] || name[l] == '/')) return 1;
    }
    return 0;
}
static void close_file(TarReader *r) {
    if (!r->f) return;
    if (fclose(r->f)) fatal(r, r->cur, "write error");
    else if (r->cur) os_set_meta(r->cur, r->mode, r->cur_mtime, 0);
    r->f = NULL;
    free(r->cur);
    r->cur = NULL;
}
static int entry(TarReader *r) {
    const uint8_t *h = r->hdr;
    unsigned sum = 0;
    int zero = 1;
    for (int i = 0; i < BLOCK; i++) { sum += i >= 148 && i < 156 ? ' ' : h[i]; zero &= !h[i]; }
    if (zero) { r->state = 3; return 1; }
    if (sum != number(h + 148, 8)) return fatal(r, NULL, "damaged archive (header checksum)");
    const char type = (char)h[156];
    uint64_t size = number(h + 124, 12);
    if (type == 'x' || type == 'g' || type == 'L' || type == 'K') {
        if (size > 1 << 20) return fatal(r, NULL, "damaged archive (oversized header)");
        r->meta_type = type;
        r->meta_n = 0;
        r->left = size;
        r->padding = (BLOCK - size % BLOCK) % BLOCK;
        r->state = 2;
        return 1;
    }
    char name[260], link[101];
    size_t n = 0;
    if (h[345] && !memcmp(h + 257, "ustar", 5)) { while (n < 155 && h[345 + n]) { name[n] = (char)h[345 + n]; n++; } name[n++] = '/'; }
    for (int i = 0; i < 100 && h[i]; i++) name[n++] = (char)h[i];
    name[n] = 0;
    memcpy(link, h + 157, 100);
    link[100] = 0;
    char *full = r->path ? r->path : dup_str(name);
    char *target = r->link ? r->link : dup_str(link);
    r->path = r->link = NULL;
    if (r->has_size) size = r->pax_size;
    const int64_t mtime = r->has_mtime ? r->mtime : (int64_t)number(h + 136, 12);
    const unsigned mode = (unsigned)number(h + 100, 8) & 0777;
    r->has_size = r->has_mtime = 0;
    if (!full || !target) { free(full); free(target); return fatal(r, NULL, "out of memory"); }
    const int is_dir = type == '5', is_link = type == '2', is_file = type == '0' || type == 0 || type == '7';
    if (is_dir || is_link || type == '1') size = 0;
    r->left = size;
    r->padding = (BLOCK - size % BLOCK) % BLOCK;
    r->state = 1;
    size_t l = strlen(full);
    while (l && full[l - 1] == '/') full[--l] = 0;
    while (l > 1 && full[0] == '.' && full[1] == '/') { memmove(full, full + 2, l - 1); l -= 2; }
    int ok = 1;
    if (!l || !strcmp(full, ".") || !wanted(r, full)) {}
    else if (r->flags & TAR_LIST) {
        printf("%c %12llu  %s%s%s%s\n", is_dir ? 'd' : is_link ? 'l' : is_file ? '-' : '?', (unsigned long long)size, full, is_dir ? "/" : "", is_link ? " -> " : "", is_link ? target : "");
        if (is_file) { r->files++; r->bytes += size; }
    } else if (!safe_name(full)) warn(r, full, "skipped: the name would leave the destination directory or is not allowed here");
    else {
        char *path = join(r->dir, full);
        if (!path) ok = fatal(r, NULL, "out of memory");
        else if (!make_parents(r, path)) ok = fatal(r, path, "cannot create directory");
        else if (is_dir) {
            if (!os_mkdir(path)) ok = fatal(r, path, "cannot create directory");
            else if (!add_later(r, path, NULL, mode, mtime)) ok = fatal(r, NULL, "out of memory");
        } else if (is_link) {
            if (!safe_link(full, target)) warn(r, full, "skipped: the link points outside the destination directory");
            else if (!add_later(r, path, target, mode, mtime)) ok = fatal(r, NULL, "out of memory");
        } else if (is_file) {
            if (r->flags & TAR_OVERWRITE) os_remove(path); /* never write through an existing link */
            r->f = os_create_new(path);
            if (!r->f) {
                OsStat s;
                ok = fatal(r, path, os_stat(path, &s, 0) ? "already exists (use --force to overwrite)" : "cannot be created");
            } else {
                r->cur = path;
                path = NULL;
                r->mode = mode;
                r->cur_mtime = mtime;
                r->files++;
                r->bytes += size;
            }
        } else warn(r, full, "skipped: unsupported entry type");
        if (ok && r->flags & TAR_VERBOSE) fprintf(stderr, "%s\n", full);
        free(path);
    }
    free(full);
    free(target);
    if (ok && !r->left) { close_file(r); if (!r->padding) r->state = 0; }
    return ok && !r->failed;
}
static int metadata(TarReader *r) {
    r->meta[r->meta_n] = 0;
    if (r->meta_type == 'L') { free(r->path); return (r->path = dup_str(r->meta)) != NULL; }
    if (r->meta_type == 'K') { free(r->link); return (r->link = dup_str(r->meta)) != NULL; }
    if (r->meta_type == 'g') return 1;
    for (size_t p = 0; p < r->meta_n;) {
        char *end;
        const unsigned long len = strtoul(r->meta + p, &end, 10);
        if (len < 5 || len > r->meta_n - p || *end != ' ' || r->meta[p + len - 1] != '\n') return fatal(r, NULL, "damaged archive (extended header)");
        r->meta[p + len - 1] = 0;
        char *key = end + 1, *val = strchr(key, '=');
        if (!val) return fatal(r, NULL, "damaged archive (extended header)");
        *val++ = 0;
        if (!strcmp(key, "path")) { free(r->path); if (!(r->path = dup_str(val))) return fatal(r, NULL, "out of memory"); }
        else if (!strcmp(key, "linkpath")) { free(r->link); if (!(r->link = dup_str(val))) return fatal(r, NULL, "out of memory"); }
        else if (!strcmp(key, "size")) { r->pax_size = strtoull(val, NULL, 10); r->has_size = 1; }
        else if (!strcmp(key, "mtime")) { r->mtime = strtoll(val, NULL, 10); r->has_mtime = 1; }
        p += len;
    }
    return 1;
}
int tar_feed(TarReader *r, const uint8_t *d, size_t n) {
    while (n && !r->failed) {
        if (r->state == 3) return 1;            /* padding after the end */
        if (r->state == 0) {
            const size_t k = BLOCK - r->have < n ? BLOCK - r->have : n;
            memcpy(r->hdr + r->have, d, k);
            r->have += k; d += k; n -= k;
            if (r->have == BLOCK) { r->have = 0; if (!entry(r)) return 0; if (r->state == 2 && !r->left) { r->state = 0; } }
            continue;
        }
        if (r->left) {
            const size_t k = r->left < n ? (size_t)r->left : n;
            if (r->state == 1) { if (r->f && fwrite(d, 1, k, r->f) != k) return fatal(r, r->cur, "write error"); }
            else {
                if (r->meta_n + k + 1 > r->meta_cap) {
                    char *q = realloc(r->meta, r->meta_cap = r->meta_n + k + 1024);
                    if (!q) return fatal(r, NULL, "out of memory");
                    r->meta = q;
                }
                memcpy(r->meta + r->meta_n, d, k);
                r->meta_n += k;
            }
            r->left -= k; d += k; n -= k;
            if (r->left) continue;
            if (r->state == 1) close_file(r);
            else if (!metadata(r)) return 0;
            if (r->failed) return 0;
        }
        if (r->padding) {
            const size_t k = r->padding < n ? (size_t)r->padding : n;
            r->padding -= k; d += k; n -= k;
        }
        if (!r->padding) r->state = 0;
    }
    return !r->failed;
}
int tar_close(TarReader *r, uint64_t *files, uint64_t *bytes) {
    if (r->f) { close_file(r); }
    if (!r->failed && r->state != 3) fatal(r, NULL, "archive ends unexpectedly");
    for (size_t i = r->nlater; i-- > 0;) {      /* children before parents: times stay right */
        Later *l = &r->later[i];
        if (l->link && !r->failed) {
            if (r->flags & TAR_OVERWRITE) os_remove(l->path);
            if (!os_symlink(l->target, l->path)) warn(r, l->path, "symbolic link could not be created");
        }
    }
    for (size_t i = r->nlater; i-- > 0;) {
        Later *l = &r->later[i];
        if (!l->link && !r->failed) os_set_meta(l->path, l->mode, l->mtime, 1);
        free(l->path);
        free(l->target);
    }
    if (files) *files = r->files;
    if (bytes) *bytes = r->bytes;
    const int ok = !r->failed && !r->warned;
    free(r->later); free(r->meta); free(r->path); free(r->link); free(r->cur); free(r->dir);
    free(r);
    return ok;
}
