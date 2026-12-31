/* The few operating system services the tool needs.
 * Copyright (c) 2026 Taiizor. MIT License. */
#ifndef SCHEAT_OS_H
#define SCHEAT_OS_H
#include <stdint.h>
#include <stdio.h>

enum { OS_NONE, OS_FILE, OS_DIR, OS_LINK, OS_OTHER };
typedef struct { int type; uint64_t size; int64_t mtime; unsigned mode; uint64_t id; } OsStat;

int os_stat(const char *path, OsStat *s, int follow);      /* type OS_NONE: does not exist */
FILE *os_open(const char *path, const char *mode);         /* UTF-8 names on every system */
FILE *os_create_new(const char *path);                     /* fails if the file exists */
int os_mkdir(const char *path);                            /* 1: exists now */
int os_remove(const char *path);
int os_replace(const char *from, const char *to);
int os_close_with_meta(FILE *f, const char *path, unsigned mode, int64_t mtime); /* 0: writing failed */
int os_set_dir_meta(const char *path, unsigned mode, int64_t mtime);
int os_symlink(const char *target, const char *path);
int os_readlink(const char *path, char *buf, size_t cap);  /* length, or -1 */
/* Names in a directory, sorted; free with os_free_list */
char **os_list(const char *path, size_t *n);
void os_free_list(char **l, size_t n);
void os_binary_stdio(void);
int os_is_terminal(FILE *f);
double os_now(void);
char **os_utf8_args(int *argc, char **argv);               /* Windows: real Unicode arguments */
uint64_t os_total_memory(void);
#endif
