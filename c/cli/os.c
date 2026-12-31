/* Operating system services: POSIX and Windows.
 * Copyright (c) 2026 Taiizor. MIT License. */
#if !defined(_WIN32)
#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#define _DARWIN_C_SOURCE
#endif
#include "os.h"
#include <stdlib.h>
#include <string.h>

static int by_name(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
void os_free_list(char **l, size_t n) {
    for (size_t i = 0; i < n; i++) free(l[i]);
    free(l);
}
static char *copy_str(const char *s) {
    const size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}
static int list_add(char ***l, size_t *n, size_t *cap, const char *name) {
    if (!strcmp(name, ".") || !strcmp(name, "..")) return 1;
    if (*n == *cap) {
        char **q = realloc(*l, (*cap = *cap * 2 + 16) * sizeof *q);
        if (!q) return 0;
        *l = q;
    }
    return ((*l)[*n] = copy_str(name)) != NULL && ++*n;
}

#if defined(_WIN32)
#if !defined(_WIN32_WINNT)
#define _WIN32_WINNT 0x0601
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <fcntl.h>
#include <io.h>

static wchar_t *wide(const char *s) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t *w = n > 0 ? malloc((size_t)n * sizeof *w) : NULL;
    if (w) MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}
static char *utf8(const wchar_t *w) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    char *s = n > 0 ? malloc((size_t)n) : NULL;
    if (s) WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL);
    return s;
}
int os_stat(const char *path, OsStat *s, int follow) {
    (void)follow;
    memset(s, 0, sizeof *s);
    wchar_t *w = wide(path);
    WIN32_FILE_ATTRIBUTE_DATA a;
    const int ok = w && GetFileAttributesExW(w, GetFileExInfoStandard, &a);
    free(w);
    if (!ok) return 0;
    s->type = a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY ? OS_DIR : OS_FILE;
    if (a.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT && s->type == OS_DIR) s->type = OS_OTHER; /* junctions could loop */
    s->size = (uint64_t)a.nFileSizeHigh << 32 | a.nFileSizeLow;
    s->mtime = (int64_t)(((uint64_t)a.ftLastWriteTime.dwHighDateTime << 32 | a.ftLastWriteTime.dwLowDateTime) / 10000000u) - 11644473600ll;
    s->mode = s->type == OS_DIR ? 0755 : a.dwFileAttributes & FILE_ATTRIBUTE_READONLY ? 0444 : 0644;
    return 1;
}
FILE *os_open(const char *path, const char *mode) {
    wchar_t *w = wide(path), m[8];
    size_t i = 0;
    for (; mode[i] && i < 7; i++) m[i] = (wchar_t)mode[i];
    m[i] = 0;
    FILE *f = w ? _wfopen(w, m) : NULL;
    free(w);
    return f;
}
FILE *os_create_new(const char *path) {
    OsStat s;
    return os_stat(path, &s, 0) ? NULL : os_open(path, "wb");
}
int os_mkdir(const char *path) {
    wchar_t *w = wide(path);
    const int ok = w && (CreateDirectoryW(w, NULL) || GetLastError() == ERROR_ALREADY_EXISTS);
    free(w);
    OsStat s;
    return ok && os_stat(path, &s, 1) && s.type == OS_DIR;
}
int os_remove(const char *path) {
    wchar_t *w = wide(path);
    const int ok = w && DeleteFileW(w);
    free(w);
    return ok;
}
int os_replace(const char *from, const char *to) {
    wchar_t *a = wide(from), *b = wide(to);
    const int ok = a && b && MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING);
    free(a);
    free(b);
    return ok;
}
static int set_meta(const char *path, unsigned mode, int64_t mtime, int is_dir) {
    wchar_t *w = wide(path);
    if (!w) return 0;
    HANDLE h = CreateFileW(w, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | (is_dir ? FILE_FLAG_BACKUP_SEMANTICS : 0), NULL);
    int ok = 0;
    if (h != INVALID_HANDLE_VALUE) {
        const uint64_t t = (uint64_t)(mtime + 11644473600ll) * 10000000u;
        FILETIME ft = { (DWORD)t, (DWORD)(t >> 32) };
        ok = SetFileTime(h, NULL, NULL, &ft) != 0;
        CloseHandle(h);
    }
    if (!is_dir && !(mode & 0200)) SetFileAttributesW(w, FILE_ATTRIBUTE_READONLY);
    free(w);
    return ok;
}
int os_close_with_meta(FILE *f, const char *path, unsigned mode, int64_t mtime) {
    if (fclose(f)) return 0;
    set_meta(path, mode, mtime, 0);
    return 1;
}
int os_set_dir_meta(const char *path, unsigned mode, int64_t mtime) { return set_meta(path, mode, mtime, 1); }
int os_symlink(const char *target, const char *path) { (void)target; (void)path; return 0; }
int os_readlink(const char *path, char *buf, size_t cap) { (void)path; (void)buf; (void)cap; return -1; }
char **os_list(const char *path, size_t *n) {
    char **l = calloc(1, sizeof *l);
    size_t cap = 1;
    *n = 0;
    const size_t pl = strlen(path);
    char *pat = malloc(pl + 3);
    if (!l || !pat) { free(l); free(pat); return NULL; }
    memcpy(pat, path, pl);
    memcpy(pat + pl, "/*", 3);
    wchar_t *w = wide(pat);
    free(pat);
    WIN32_FIND_DATAW d;
    HANDLE h = w ? FindFirstFileW(w, &d) : INVALID_HANDLE_VALUE;
    free(w);
    if (h == INVALID_HANDLE_VALUE) { free(l); return NULL; }
    int ok = 1;
    do { char *s = utf8(d.cFileName); ok = s && list_add(&l, n, &cap, s); free(s); } while (ok && FindNextFileW(h, &d));
    FindClose(h);
    if (!ok) { os_free_list(l, *n); return NULL; }
    qsort(l, *n, sizeof *l, by_name);
    return l;
}
void os_binary_stdio(void) { _setmode(_fileno(stdin), _O_BINARY); _setmode(_fileno(stdout), _O_BINARY); SetConsoleOutputCP(CP_UTF8); }
int os_is_terminal(FILE *f) { return _isatty(_fileno(f)); }
double os_now(void) {
    LARGE_INTEGER t, f;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&f);
    return (double)t.QuadPart / (double)f.QuadPart;
}
char **os_utf8_args(int *argc, char **argv) {
    wchar_t **w = CommandLineToArgvW(GetCommandLineW(), argc);
    char **a = w ? calloc((size_t)*argc + 1, sizeof *a) : NULL;
    if (!a) return argv;
    for (int i = 0; i < *argc; i++) if (!(a[i] = utf8(w[i]))) return argv;
    return a;
}
uint64_t os_total_memory(void) {
    MEMORYSTATUSEX m;
    m.dwLength = sizeof m;
    return GlobalMemoryStatusEx(&m) ? m.ullTotalPhys : 0;
}
#else
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

int os_stat(const char *path, OsStat *s, int follow) {
    struct stat st;
    memset(s, 0, sizeof *s);
    if (follow ? stat(path, &st) : lstat(path, &st)) return 0;
    s->type = S_ISREG(st.st_mode) ? OS_FILE : S_ISDIR(st.st_mode) ? OS_DIR : S_ISLNK(st.st_mode) ? OS_LINK : OS_OTHER;
    s->size = (uint64_t)st.st_size;
    s->mtime = (int64_t)st.st_mtime;
    s->mode = (unsigned)st.st_mode & 0777;
    s->id = (uint64_t)st.st_ino ^ (uint64_t)st.st_dev << 48;
    return 1;
}
FILE *os_open(const char *path, const char *mode) { return fopen(path, mode); }
FILE *os_create_new(const char *path) {
    const int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0666);
    return fd < 0 ? NULL : fdopen(fd, "wb");
}
int os_mkdir(const char *path) {
    OsStat s;
    if (!mkdir(path, 0777)) return 1;
    return errno == EEXIST && os_stat(path, &s, 0) && s.type == OS_DIR;
}
int os_remove(const char *path) { return !unlink(path); }
int os_replace(const char *from, const char *to) { return !rename(from, to); }
/* Through the open file, never by name: somebody else may have put a link in its place */
static int set_meta(int fd, unsigned mode, int64_t mtime) {
    const struct timespec t[2] = { { 0, UTIME_OMIT }, { (time_t)mtime, 0 } };
    const int a = fchmod(fd, (mode_t)(mode & 0777)), b = futimens(fd, t);
    return !a && !b;
}
int os_close_with_meta(FILE *f, const char *path, unsigned mode, int64_t mtime) {
    (void)path;
    const int ok = !fflush(f);
    set_meta(fileno(f), mode, mtime);
    return !fclose(f) && ok;
}
int os_set_dir_meta(const char *path, unsigned mode, int64_t mtime) {
    const int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (fd < 0) return 0;
    const int ok = set_meta(fd, mode, mtime);
    close(fd);
    return ok;
}
int os_symlink(const char *target, const char *path) { return !symlink(target, path); }
int os_readlink(const char *path, char *buf, size_t cap) {
    const ssize_t n = readlink(path, buf, cap);
    return n < 0 || (size_t)n >= cap ? -1 : (int)n;
}
char **os_list(const char *path, size_t *n) {
    DIR *d = opendir(path);
    *n = 0;
    if (!d) return NULL;
    char **l = calloc(1, sizeof *l);
    size_t cap = 1;
    int ok = l != NULL;
    for (struct dirent *x; ok && (x = readdir(d));) ok = list_add(&l, n, &cap, x->d_name);
    closedir(d);
    if (!ok) { if (l) os_free_list(l, *n); return NULL; }
    qsort(l, *n, sizeof *l, by_name);
    return l;
}
void os_binary_stdio(void) {}
int os_is_terminal(FILE *f) { return isatty(fileno(f)); }
double os_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}
char **os_utf8_args(int *argc, char **argv) { (void)argc; return argv; }
uint64_t os_total_memory(void) {
    const long p = sysconf(_SC_PHYS_PAGES), s = sysconf(_SC_PAGESIZE);
    return p > 0 && s > 0 ? (uint64_t)p * (uint64_t)s : 0;
}
#endif
