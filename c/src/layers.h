#ifndef SCHEAT_LAYERS_H
#define SCHEAT_LAYERS_H
#include "common.h"
/* Reversible transformations applied to the whole frame before modelling.
 * forward: returns 0 if there is nothing to do (out and side are then unused).
 * inverse: writes exactly `org` bytes. Hints survive the forward pass.
 * max_scratch: most extra memory any stream needs to be rebuilt (raised by forward, a limit for inverse). */
enum { LAYER_RECOMPRESS = 1, LAYER_BRANCH = 2, LAYER_DEDUP = 3, LAYER_SPLIT = 4, LAYER_COPIES = 5, LAYER_ARM64 = 6 }; /* 4, 5: since 1.2; 6: since 1.3 */

/* Where streams may start: in later passes only in what the pass before has unpacked. NULL: anywhere */
typedef struct { size_t a, end; } Range;
typedef struct { Range *r; size_t n; } Ranges;
int recompress_forward(Env *e, int threads, const u8 *b, size_t n, size_t max_out, Buf *out, Buf *side, Hints *h, Ranges *fresh, u64 *max_scratch);
void recompress_inverse(Env *e, int threads, const u8 *t, size_t n, const u8 *side, size_t sn, u8 *out, size_t org, u64 max_scratch);

void branch_inverse(Env *e, u8 *b, size_t n, const u8 *side, size_t sn);

int split_forward(Env *e, int threads, const u8 *b, size_t n, Buf *out, Buf *side, Hints *h);
void split_inverse(Env *e, const u8 *t, size_t n, const u8 *side, size_t sn, u8 *out, size_t org);

int arm64_forward(Env *e, int threads, const u8 *b, size_t n, Buf *out, Buf *side, Hints *h);
void arm64_inverse(Env *e, const u8 *t, size_t n, const u8 *side, size_t sn, u8 *out, size_t org);

/* Returns the kind of layer: LAYER_DEDUP or LAYER_COPIES */
int dedup_forward(Env *e, const u8 *b, size_t n, size_t groups, Buf *out, Buf *side, Hints *h);
void dedup_inverse(Env *e, const u8 *t, size_t n, const u8 *side, size_t sn, u8 *out, size_t org, int layer);

/* Hints about uncompressed media and machine code */
void hint_add(Env *e, Hints *h, size_t a, size_t end, int kind, u32 par);
void hint_pixels(Env *e, Hints *h, size_t a, size_t end, size_t row, size_t bpp);
typedef struct { size_t at, del, ins; } Edit;                       /* sorted by `at` */
void hints_remap(Hints *h, const Edit *ed, size_t n);
void hints_sort(Hints *h);
const Hint *hint_at(const Hints *h, size_t a, size_t end);          /* covers most of [a, end)? */
void media_scan(Env *e, const u8 *b, size_t n, Hints *h);           /* BMP, PNM, TIFF, WAV */
#endif
