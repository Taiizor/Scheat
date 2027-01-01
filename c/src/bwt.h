#ifndef SCHEAT_BWT_H
#define SCHEAT_BWT_H
#include "common.h"
/* Burrows-Wheeler transform with a small model for its result: for prose, databases and the like, where it needs
 * a tenth of the time of context mixing for about the same size. A block is sorted as a whole, and its result
 * is coded in independent sections. */
#if defined(FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION)
#define BWT_BLOCK 6u                    /* several blocks and sections in small inputs, too */
#define BWT_SECTION 2u
#else
#define BWT_BLOCK 2048u                 /* segments: 64 MB */
#define BWT_SECTION 128u                /* 4 MB */
#endif
#define BWT_ROWS 8                      /* places where undoing it starts */
/* t: the result, n bytes; row: where the decoder starts */
void bwt_sort(Env *e, const u8 *s, size_t n, u8 *t, u32 row[BWT_ROWS]);
void bwt_code(Env *e, Rc *c, u8 *t, size_t n);
/* Undoes the sorting of the segments seg[0, cnt) of t, which hold n bytes, in place */
void bwt_restore(Env *e, int threads, u8 *t, const u32 *seg, size_t n, const u32 row[BWT_ROWS]);
u64 bwt_memory(u64 n);                  /* for decoding a block */
#endif
