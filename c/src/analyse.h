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
#endif
