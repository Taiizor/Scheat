/* The bit loop of context mixing with AVX2. A file of its own, because some compilers need an option for it.
 * Copyright (c) 2026 Taiizor. MIT License. */
#include "mix_model.h"
#if MIX_HAS_AVX2
#include <immintrin.h>
#if defined(_MSC_VER) && !defined(__clang__)
#pragma fp_contract(off)            /* /arch:AVX2 would allow it, and change the results */
#define AVX2
#else
#define AVX2 __attribute__((target("avx2")))
#endif

static inline long long load8(const void *p) { long long v; memcpy(&v, p, 8); return v; }
static inline int load4(const void *p) { int v; memcpy(&v, p, 4); return v; }
/* n values of 4 bytes at t + size * at[i] */
AVX2 ALWAYS_INLINE __m256i pick(const void *t, int size, const u32 *at, int n) {
#define ONE(i) load4((const u8 *)t + (size_t)at[i] * (size_t)size)
    __m128i a = _mm_insert_epi32(_mm_cvtsi32_si128(ONE(0)), ONE(1), 1), b;
    if (n > 2) a = _mm_insert_epi32(a, ONE(2), 2);
    if (n > 3) a = _mm_insert_epi32(a, ONE(3), 3);
    if (n <= 4) return _mm256_inserti128_si256(_mm256_setzero_si256(), a, 0);
    b = _mm_insert_epi32(_mm_insert_epi32(_mm_cvtsi32_si128(ONE(4)), ONE(5), 1), ONE(6), 2);
    if (n > 7) b = _mm_insert_epi32(b, ONE(7), 3);
    return _mm256_inserti128_si256(_mm256_castsi128_si256(a), b, 1);
#undef ONE
}
#define MIX_FULL 2
#define MIX_NAME mix_max_avx2
#define MIX_SCOPE AVX2
#define MIX_AVX2 1
#include "mix_code.inc"
#define MIX_FULL 1
#define MIX_NAME mix_full_avx2
#define MIX_SCOPE AVX2
#define MIX_AVX2 1
#include "mix_code.inc"
#define MIX_FULL 0
#define MIX_NAME mix_lite_avx2
#define MIX_SCOPE AVX2
#define MIX_AVX2 1
#include "mix_code.inc"
#else
typedef int mix_avx2_is_not_used;       /* a file must not be empty */
#endif
