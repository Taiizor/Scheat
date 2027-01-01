#ifndef SCHEAT_MIX_H
#define SCHEAT_MIX_H
#include "common.h"
/* Context mixing model for text, code, tables, executables and pixels.
 * Parameter of a segment: 0 text, 1 binary, 2..16383 records of that many
 * bytes, PIX_PAR(row, class) for 8-bit pixels, or PAR_X86 and PAR_ARM64 for machine code without its addresses. */
typedef struct Mix Mix;
void mix_tables(void);                  /* called once by sch_tables_init() */
/* bytes: total input the model will see; full: context set, 0 (light), 1 or 2 (maximum);
 * skip: bytes that are almost certain are coded with one decision (since 1.5) */
Mix *mix_new(Env *e, size_t bytes, int full, int tab_bits, int skip);
Mix *mix_clone(Env *e, const Mix *w);
void mix_free(Env *e, Mix *m);
Mix *mix_detach(Env *e, Mix *m);        /* survives the Env; release with mix_free_detached() */
void mix_free_detached(Mix *m);
size_t mix_memory(size_t bytes, int full, int tab_bits, int skip);
void mix_code(Mix *m, Rc *c, u8 *s, size_t a, size_t end, u32 par);
#endif
