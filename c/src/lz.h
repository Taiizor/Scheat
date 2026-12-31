#ifndef SCHEAT_LZ_H
#define SCHEAT_LZ_H
#include "common.h"
/* Dictionary coder for the fast levels. `effort` 1..5 only affects the encoder. */
void lz_encode(Env *e, Rc *c, const u8 *s, size_t n, int effort);
void lz_decode(Env *e, Rc *c, u8 *s, size_t n);
size_t lz_memory(void);
#endif
