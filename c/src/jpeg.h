#ifndef SCHEAT_JPEG_H
#define SCHEAT_JPEG_H
#include "common.h"
/* Lossless JPEG recompression: undo the Huffman coding, model the DCT
 * coefficients, and rebuild the file bit for bit. Baseline, extended and
 * progressive Huffman JPEGs with 8 bits per sample are supported. */
typedef struct Jpeg Jpeg;
/* Parse the JPEG starting at b. Returns NULL if it is not one we can rebuild
 * exactly. *used: bytes covered; header bytes (everything but the entropy
 * coded data) are appended to *head. On failure *used tells how much was read. */
Jpeg *jpeg_parse(Env *e, const u8 *b, size_t n, size_t *used, Buf *head);
/* Prepare decoding from the header bytes. org: size of the original file. */
Jpeg *jpeg_from_header(Env *e, const u8 *head, size_t n, size_t org, int pad, u64 max_coef);
u64 jpeg_coef_bytes(const Jpeg *j);
int jpeg_pad(const Jpeg *j);
void jpeg_code(Jpeg *j, Rc *c);                 /* coefficients <-> arithmetic coder */
void jpeg_write(Jpeg *j, const u8 *head, size_t n, Buf *out);
void jpeg_free(Env *e, Jpeg *j);
#endif
