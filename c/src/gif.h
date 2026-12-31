#ifndef SCHEAT_GIF_H
#define SCHEAT_GIF_H
#include "bits.h"
/* GIF image data: LZW codes in sub-blocks. The region starts at the byte
 * holding the minimum code size and ends with the block terminator. */
typedef struct { u8 *px; size_t n; u32 *clear; size_t nc; int bits; size_t used; } GifParsed; /* clear: codes before each clear code */
typedef struct GifModel GifModel;
GifModel *gif_model_new(Env *e);
int gif_parse(Env *e, const u8 *b, size_t n, size_t max_px, GifParsed *p);
void gif_code(Env *e, GifModel *m, Rc *c, const u8 *px, size_t n, int bits, const GifParsed *p, Buf *out);
void gif_parsed_free(Env *e, GifParsed *p);
#endif
