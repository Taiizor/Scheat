/* Reading and writing tar streams for the command line tool.
 * Copyright (c) 2026 Taiizor. MIT License. */
#ifndef SCHEAT_TAR_H
#define SCHEAT_TAR_H
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* ---------- writing ---------- */
typedef struct {
    int (*write)(void *ctx, const void *data, size_t n);   /* 0: failure */
    void *ctx;
    int verbose;
    uint64_t files, bytes;
    int warnings;
} TarWriter;
/* Adds a file, link or directory (recursively). Returns 0 on a fatal error. */
int tar_add(TarWriter *w, const char *path);
int tar_finish(TarWriter *w);

/* ---------- reading ---------- */
typedef struct TarReader TarReader;
enum { TAR_LIST = 1, TAR_VERBOSE = 2, TAR_OVERWRITE = 4 };
/* dir: destination directory (created if missing). only: names to extract, may be NULL */
TarReader *tar_open(const char *dir, int flags, char **only, int nonly);
/* Feed any number of bytes. Returns 0 on a fatal error (a message was printed). */
int tar_feed(TarReader *r, const uint8_t *data, size_t n);
/* 1: the stream was complete and everything went well */
int tar_close(TarReader *r, uint64_t *files, uint64_t *bytes);
#endif
