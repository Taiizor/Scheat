#ifndef SCHEAT_DEFLATE_H
#define SCHEAT_DEFLATE_H
#include "bits.h"
/* Taking deflate streams apart so that they can be rebuilt bit for bit.
 *
 * A deflate stream is a list of decisions: "literal" or "copy n bytes from d
 * bytes back". Different programs decide differently for the same data. We
 * keep the uncompressed data, PREDICT the decisions by imitating zlib's match
 * search, and store only where the prediction fails. Streams written by zlib
 * cost almost nothing; other encoders cost a few percent. */

typedef struct { int type, final; u32 ntok, stored; size_t hbit, hlen; } DfBlock;
typedef struct {
    u8 *raw; size_t n, rcap;
    u32 *tok; size_t nt, tcap;                  /* 0: literal, else length << 16 | distance */
    DfBlock *blk; size_t nb, bcap;
    size_t used;                                /* bytes consumed */
} DfParsed;
typedef struct Df Df;                           /* working state, reused between streams */
Df *df_new(Env *e);
/* Decode the raw deflate stream at b. Returns 0 if it is not a valid one. */
int df_parse(Df *d, DfParsed *p, const u8 *b, size_t n, size_t max_raw);
void df_parsed_free(Env *e, DfParsed *p);

typedef struct DfModel DfModel;                 /* adaptive statistics, shared by a batch */
DfModel *df_model_new(Env *e);
void df_model_copy(DfModel *to, const DfModel *from);
int df_preset_ok(int preset);
/* Which encoder settings predict the first tokens best? */
int df_guess(Df *d, const DfParsed *p, int wbits, int first);
/* Encode (p, src given) or decode (p = NULL) the decisions for raw[0, n).
 * If w is given, the deflate stream itself is written to it. */
void df_code(Df *d, DfModel *m, Rc *c, const u8 *raw, size_t n, int preset, int wbits,
             const DfParsed *p, const u8 *src, BitW *w);
#endif
