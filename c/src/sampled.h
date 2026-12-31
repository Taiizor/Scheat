#ifndef SCHEAT_SAMPLED_H
#define SCHEAT_SAMPLED_H
#include "common.h"
/* Parameter of SEG_MONO / SEG_STEREO segments:
 *   bits 0-12  image width in samples (mono only; 0: not an image)
 *   bit  13    big-endian samples
 *   bit  14    24-bit samples instead of 16
 *   bits 15-17 offset of the first complete sample (frame) in the segment
 * SEG_PIX8: PIX_PAR(row, class) */
#define SIG_WMAX 4096u
#define SIG_BE (1u << 13)
#define SIG_24 (1u << 14)
#define SIG_PHASE(p) ((u32)(p) << 15)
int sig_par_ok(int kind, u32 par);
typedef struct Sig Sig;
Sig *sig_new(Env *e);
/* Code s[a, end). s must hold everything since the last call with cont = 0.
 * cont: this range directly follows the previous one, with the same parameters. */
void sig_code(Sig *g, Rc *c, u8 *s, size_t a, size_t end, int kind, u32 par, int cont);
#endif
