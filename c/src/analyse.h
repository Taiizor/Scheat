#ifndef SCHEAT_ANALYSE_H
#define SCHEAT_ANALYSE_H
#include "layers.h"
/* Decides how each 32 KB segment is modelled. Encoder only. */
typedef struct {
    const u8 *s;
    size_t n, nseg;
    u8 *kind;               /* results, one per segment */
    u32 *par;
    const Hints *hints;
    int mixing;             /* the general coder is the context mixer (levels 6-9) */
    int signals;            /* look for unannounced audio and images */
    int err;
} Analysis;
void analyse(Env *e, int threads, Analysis *a);
/* Which general segments are better coded as sorted text? full, tab_bits: the model they are compared with */
void find_text(Env *e, int threads, Analysis *a, int full, int tab_bits);
#endif
