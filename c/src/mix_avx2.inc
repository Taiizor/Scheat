/* One byte with AVX2: the same calculation as in mix_code.inc, for eight contexts at a time. Order 0 is the lane
 * behind the last context. At the start of four bits the buckets are turned into rows, one per slot. Table lookups
 * are single loads, because gather instructions are often slower. */
#define SET(v) _mm256_set1_epi32((int)(v))
#define BUCKET_OF(h) _mm256_slli_epi32(_mm256_and_si256(_mm256_srli_epi32(_mm256_mullo_epi32(h, SET(0x9E3779B1u)), 7), SET(mask)), 4)
#define CLAMP(v, max) _mm256_max_epi32(_mm256_min_epi32(v, SET(max)), SET(-(max)))
        __m256i vh[VECS];                                   /* hashes */
        _Alignas(32) u32 place[8 * VECS], rows[16][8 * VECS];   /* where the current buckets are, and their slots: n << 24 | history << 16 | p */
        for (int k = 0; k < VECS; k++) vh[k] = _mm256_loadu_si256((const __m256i *)(const void *)(h + 8 * k));
        /* No branch below depends on the data: a wrong guess of the processor costs more than the work it saves */
        for (int half = 4; half >= 0; half -= 4) {
            for (int k = 0; k < VECS; k++) { /* find_bucket() for all at once */
                if (!half) vh[k] = _mm256_add_epi32(vh[k], SET(c0 * 0x6F4F2A35u));
                const __m256i chk = _mm256_or_si256(_mm256_srli_epi32(_mm256_mullo_epi32(vh[k], SET(0x85EBCA6Bu)), 16), SET(1));
                __m256i pa = _mm256_add_epi32(_mm256_and_si256(BUCKET_OF(vh[k]), ours[k]), tab_at[k]);
                if (k == VECS - 1) pa = _mm256_add_epi32(pa, _mm256_and_si256(SET(half ? 0 : (c0 - 15) * 16), order0_lane));
                u32 *const at = place + 8 * k;
                _mm256_store_si256((__m256i *)(void *)at, _mm256_andnot_si256(SET(16), pa));
                /* tag and first slot of both places */
#define TWO(i, o) _mm_insert_epi64(_mm_loadl_epi64((const __m128i *)(const void *)(slots + at[i] + (o))), load8(slots + at[(i) + 1] + (o)), 1)
#define FOUR(i, o) _mm256_castsi256_ps(_mm256_inserti128_si256(_mm256_castsi128_si256(TWO(i, o)), TWO((i) + 4, o), 1))
                const __m256 e0 = FOUR(0, 0), e2 = FOUR(2, 0), f0 = FOUR(0, 16), f2 = FOUR(2, 16);
#undef TWO
#undef FOUR
                const __m256 swap = _mm256_castsi256_ps(_mm256_slli_epi32(pa, 27));     /* is the first place the odd one? */
                const __m256 te = _mm256_shuffle_ps(e0, e2, 0x88), se = _mm256_shuffle_ps(e0, e2, 0xdd), to = _mm256_shuffle_ps(f0, f2, 0x88), so = _mm256_shuffle_ps(f0, f2, 0xdd);
                const __m256i ta = _mm256_castps_si256(_mm256_blendv_ps(te, to, swap)), tb = _mm256_castps_si256(_mm256_blendv_ps(to, te, swap));
                const __m256i na8 = _mm256_srli_epi32(_mm256_castps_si256(_mm256_blendv_ps(se, so, swap)), 24), nb8 = _mm256_srli_epi32(_mm256_castps_si256(_mm256_blendv_ps(so, se, swap)), 24);
                const __m256i ha = _mm256_cmpeq_epi32(ta, chk), hb = _mm256_cmpeq_epi32(tb, chk);
                const __m256i evict = _mm256_andnot_si256(_mm256_cmpeq_epi32(ta, zero), _mm256_or_si256(_mm256_cmpeq_epi32(tb, zero), _mm256_cmpgt_epi32(na8, nb8))); /* the less used one */
                const __m256i second = _mm256_and_si256(_mm256_andnot_si256(ha, _mm256_or_si256(hb, evict)), ours[k]);
                _mm256_store_si256((__m256i *)(void *)at, _mm256_xor_si256(pa, _mm256_and_si256(second, SET(16))));
                /* new buckets are written over the old ones; the others lead to a place nobody reads */
                _Alignas(32) u32 fresh[8], tag[8];
                _mm256_store_si256((__m256i *)(void *)fresh, _mm256_blendv_epi8(_mm256_xor_si256(pa, _mm256_and_si256(second, SET(16))), SET(order0_at + 20 * 16), _mm256_or_si256(_mm256_or_si256(ha, hb), _mm256_cmpeq_epi32(ours[k], zero))));
                _mm256_store_si256((__m256i *)(void *)tag, chk);
                for (int i = 0; i < CONTEXTS(k); i++) {
                    __m256i *const q = (__m256i *)(void *)(slots + fresh[i]);
                    _mm256_store_si256(q, _mm256_blend_epi32(SET(32768 | 1 << 16), _mm256_castsi128_si256(_mm_cvtsi32_si128((int)tag[i])), 1));
                    _mm256_store_si256(q + 1, SET(32768 | 1 << 16));
                }
                for (int i = 0; i < 16; i += 4) {
#define PART(j) _mm_load_si128((const __m128i *)(const void *)(slots + at[j] + i))
#define PARTS(j) (COUNT(k) > 4 ? _mm256_inserti128_si256(_mm256_castsi128_si256(PART(j)), PART((j) + 4), 1) : _mm256_inserti128_si256(zero, PART(j), 0))
                    const __m256i q0 = PARTS(0), q1 = PARTS(1), q2 = PARTS(2), q3 = COUNT(k) > 3 ? PARTS(3) : zero;
#undef PART
#undef PARTS
                    const __m256i u0 = _mm256_unpacklo_epi32(q0, q1), u1 = _mm256_unpackhi_epi32(q0, q1), u2 = _mm256_unpacklo_epi32(q2, q3), u3 = _mm256_unpackhi_epi32(q2, q3);
                    _mm256_store_si256((__m256i *)(void *)(rows[i] + 8 * k), _mm256_unpacklo_epi64(u0, u2));
                    _mm256_store_si256((__m256i *)(void *)(rows[i + 1] + 8 * k), _mm256_unpackhi_epi64(u0, u2));
                    _mm256_store_si256((__m256i *)(void *)(rows[i + 2] + 8 * k), _mm256_unpacklo_epi64(u1, u3));
                    _mm256_store_si256((__m256i *)(void *)(rows[i + 3] + 8 * k), _mm256_unpackhi_epi64(u1, u3));
                }
            }
            for (int d = 3, node = 1; d >= 0; d--) {
                const int b = half + d;
                u32 *const now = rows[node];
                i32 *const row1 = m->apm1[c0 | o1 << 8];
                /* the rows for the next bit: two next to each other, two elsewhere */
                const i32 *const n1 = m->apm1[(c0 * 2 & 255) | o1 << 8];
                PREFETCH(n1 + 8); PREFETCH(n1 + 16); PREFETCH(n1 + 33); PREFETCH(n1 + 41);
#if MIX_FULL
                const u32 c2 = c0 * 0x9D5u;
                i32 *const row2 = m->apm2[(o3 ^ c2) & 0xffff];
                const i32 *const n2 = m->apm2[(o3 ^ (c2 * 2)) & 0xffff], *const n3 = m->apm2[(o3 ^ (c2 * 2 + 0x9D5u)) & 0xffff];
                PREFETCH(n2 + 8); PREFETCH(n2 + 16); PREFETCH(n3 + 8); PREFETCH(n3 + 16);
#endif
                if (b == 4) for (int k = 0; k < VECS; k++) { /* the next buckets: one of two for every context */
                    const __m256i n0 = _mm256_add_epi32(vh[k], SET(c0 * 2 * 0x6F4F2A35u));
                    i32 next0[8], next1[8];
                    _mm256_storeu_si256((__m256i *)(void *)next0, _mm256_add_epi32(_mm256_andnot_si256(SET(16), BUCKET_OF(n0)), tab_at[k]));
                    _mm256_storeu_si256((__m256i *)(void *)next1, _mm256_add_epi32(_mm256_andnot_si256(SET(16), BUCKET_OF(_mm256_add_epi32(n0, SET(0x6F4F2A35u)))), tab_at[k]));
                    for (int i = 0; i < (na - 8 * k > 8 ? 8 : na - 8 * k); i++) {
                        PREFETCH(slots + next0[i]); PREFETCH(slots + next0[i] + 16);
                        PREFETCH(slots + next1[i]); PREFETCH(slots + next1[i] + 16);
                    }
                }

                /* 1. every context predicts */
                __m256i sl[VECS], n[VECS], some[VECS], ip[VECS], x1[VECS], x2[VECS];
                _Alignas(32) u32 map_to[8 * VECS];
                for (int k = 0; k < VECS; k++) {
                    u32 p12[8];
                    sl[k] = _mm256_load_si256((const __m256i *)(const void *)(now + 8 * k));
                    n[k] = _mm256_and_si256(_mm256_srli_epi32(sl[k], 24), live[k]);
                    some[k] = _mm256_cmpgt_epi32(n[k], zero);
                    const __m256i class = _mm256_add_epi32(_mm256_add_epi32(_mm256_cmpgt_epi32(n[k], SET(7)), _mm256_cmpgt_epi32(n[k], SET(15))), _mm256_cmpgt_epi32(n[k], SET(39)));
                    _mm256_store_si256((__m256i *)(void *)(map_to + 8 * k), _mm256_add_epi32(_mm256_sub_epi32(_mm256_and_si256(_mm256_srli_epi32(sl[k], 14), SET(255 << 2)), class), map_at[k]));
                    ip[k] = pick(maps, 4, map_to + 8 * k, COUNT(k));    /* stretch(p) << 16 | p */
                    _mm256_storeu_si256((__m256i *)(void *)p12, _mm256_srli_epi32(_mm256_and_si256(sl[k], low), 4));
                    x1[k] = _mm256_srai_epi32(_mm256_madd_epi16(pick(sch_stretch, 2, p12, COUNT(k)), _mm256_min_epi32(n[k], SET(4))), 2);
                    x2[k] = _mm256_and_si256(_mm256_srai_epi32(ip[k], 16), some[k]);
                }
                const int seen = mix_bits_used[_mm256_movemask_ps(_mm256_castsi256_ps(some[0])) & orders];
                const int mbit = (int)(expect >> b) & 1, ms = mq & agrees;
                const int pst = stretch16((u32)pm), match = ((pst ^ (mbit - 1)) - (mbit - 1)) & agrees;
                if (mode == 3) { /* pixels: the predicted distribution instead of order 0 */
                    const int v = (int)(c0 << (b + 1) & 255);
                    x1[VECS - 1] = _mm256_blendv_epi8(x1[VECS - 1], SET(stretch16(logistic_bit(v, 1 << b, pd32, slope))), order0_lane);
                    x2[VECS - 1] = _mm256_blendv_epi8(x2[VECS - 1], SET(stretch16(logistic_bit(v, 1 << b, pd32, slope * 2 / 5))), order0_lane);
                }

                /* 2. a small gated network combines them */
#if MIX_FULL == 2
                const __m256i x[4] = { x1[0], x2[0], _mm256_blend_epi32(x1[1], SET(match), 0x80), _mm256_blend_epi32(x2[1], SET(77), 0x80) };
                enum { SUMS = 4, NETS = 3 };
#elif MIX_FULL
                const __m256i x[3] = { x1[0], x2[0], _mm256_inserti128_si256(_mm256_blend_epi32(x1[1], SET(match), 8), _mm256_castsi256_si128(_mm256_blend_epi32(x2[1], SET(77), 8)), 1) };
                enum { SUMS = 3, NETS = 3 };
#else
                const __m256i x[2] = { _mm256_blend_epi32(x1[0], SET(match), 0x80), _mm256_blend_epi32(x2[0], SET(77), 0x80) };
                enum { SUMS = 2, NETS = 2 };
#endif
                i32 *const w[3] = { m->w_c0[set][c0], m->w_state[set][seen * 32 + ms * 8 + b],
#if MIX_FULL
                                    wbs[b]
#endif
                };
                __m256i sum[4] = { zero, zero, zero, zero };
                for (int k = 0; k < NETS; k++) for (int i = 0; i < SUMS; i++)
                    sum[k] = _mm256_add_epi32(sum[k], _mm256_srai_epi32(_mm256_mullo_epi32(_mm256_load_si256((const __m256i *)(const void *)(w[k] + 8 * i)), x[i]), 10));
                const __m256i pairs = _mm256_hadd_epi32(_mm256_hadd_epi32(sum[0], sum[1]), _mm256_hadd_epi32(sum[2], sum[3]));
                const __m128i dots = _mm_add_epi32(_mm256_castsi256_si128(pairs), _mm256_extracti128_si256(pairs, 1)), dots1 = _mm_srli_epi64(dots, 32);
                __m128i *const w2 = (__m128i *)(void *)m->w_final[set][ms * 256 + (int)c0];   /* w_c0, w_state, the other one */
                const __m128i vw2 = _mm_load_si128(w2);
                const __m128i both = _mm_add_epi64(_mm_mul_epi32(dots, vw2), _mm_mul_epi32(dots1, _mm_srli_epi64(vw2, 32)));
                const i64 st64 = _mm_cvtsi128_si64(_mm_add_epi64(both, _mm_unpackhi_epi64(both, both))) >> 16;
                const i32 st = st64 > SQ_MAX ? SQ_MAX : st64 < -SQ_MAX ? -SQ_MAX : (i32)st64;
                const int p0 = squash14(st);
                i32 *a1;
                const int q1 = apm_get(row1, st, &a1);
#if MIX_FULL
                i32 *a2;
                const int q2 = apm_get(row2, st, &a2);
                int p = (2 * p0 + 3 * q1 + 3 * q2) >> 3;
#else
                int p = (p0 + q1) >> 1;
#endif
                p = p < 1 ? 1 : p > 65535 ? 65535 : p;

                /* 3. code the bit */
                const int bit = rc_bit_even(c, (u32)p, byte >> b & 1);

                /* 4. learn from it */
                const i32 y = -bit & 65535;
                const __m128i e2 = _mm_set1_epi32(y - p0);
                const __m128i d0 = _mm_srli_epi64(_mm_mul_epi32(dots, e2), 23), d1 = _mm_srli_epi64(_mm_mul_epi32(dots1, e2), 23);
                _mm_store_si128(w2, _mm_max_epi32(_mm_min_epi32(_mm_add_epi32(vw2, _mm_blend_epi16(d0, _mm_slli_epi64(d1, 32), 0xcc)), _mm_set1_epi32(1 << 18)), _mm_set1_epi32(-(1 << 18))));
                *a1 += ((bit << 22) - *a1) >> 6;
#if MIX_FULL
                *a2 += ((bit << 22) - *a2) >> 6;
#endif
                { /* the error of every net: y - squash14(dot), times the learning rate */
                    __m128i v = _mm_add_epi32(_mm_max_epi32(_mm_min_epi32(dots, _mm_set1_epi32(SQ_MAX)), _mm_set1_epi32(-SQ_MAX)), _mm_set1_epi32(12 * 16384));
                    const __m128i f = _mm_and_si128(v, _mm_set1_epi32(127));
                    /* two neighbours at once, minus 32768 each to fit into signed numbers */
                    u32 at[4];
                    _mm_storeu_si128((__m128i *)(void *)at, _mm_srli_epi32(v, 7));
                    const __m128i t = _mm_xor_si128(_mm256_castsi256_si128(pick(sch_squash, 2, at, NETS)), _mm_set1_epi32((int)0x80008000u));
                    v = _mm_srai_epi32(_mm_add_epi32(_mm_madd_epi16(t, _mm_or_si128(_mm_sub_epi32(_mm_set1_epi32(128), f), _mm_slli_epi32(f, 16))), _mm_set1_epi32(32768 * 128)), 7);
                    v = _mm_srai_epi32(_mm_mullo_epi32(_mm_sub_epi32(_mm_set1_epi32(y), v), _mm_set1_epi32(lr)), 10);
                    const __m256i e[3] = { _mm256_broadcastd_epi32(v), _mm256_broadcastd_epi32(_mm_shuffle_epi32(v, 1)), _mm256_broadcastd_epi32(_mm_shuffle_epi32(v, 2)) };
                    for (int k = 0; k < NETS; k++) for (int i = 0; i < SUMS; i++) {
                        __m256i *const to = (__m256i *)(void *)(w[k] + 8 * i);
                        const __m256i step = _mm256_srai_epi32(_mm256_add_epi32(_mm256_mullo_epi32(x[i], e[k]), SET(8192)), 14);
                        _mm256_store_si256(to, CLAMP(_mm256_add_epi32(_mm256_load_si256(to), step), W_MAX));
                    }
                }
                const __m256i vy = SET(y);
                for (int k = 0; k < VECS; k++) {
                    u32 p12[8], new_ip[8];
                    const __m256i p16 = _mm256_and_si256(sl[k], low);
                    /* mix_rate[]: 655360 / (10 n + 16), at least 409 */
                    const __m256i vrate = _mm256_max_epi32(_mm256_cvttps_epi32(_mm256_div_ps(_mm256_set1_ps(655360.0f), _mm256_cvtepi32_ps(_mm256_add_epi32(_mm256_add_epi32(_mm256_slli_epi32(n[k], 3), _mm256_add_epi32(n[k], n[k])), SET(16))))), SET(409));
                    const __m256i np = _mm256_add_epi32(p16, _mm256_srai_epi32(_mm256_mullo_epi32(_mm256_sub_epi32(vy, p16), vrate), 16));
                    const __m256i nh = _mm256_or_si256(_mm256_and_si256(_mm256_add_epi32(_mm256_slli_epi32(_mm256_and_si256(sl[k], SET(0xff0000)), 1), SET(bit << 16)), SET(0xff0000)), _mm256_and_si256(sl[k], SET(0x800000)));
                    const __m256i nn = _mm256_slli_epi32(_mm256_min_epi32(_mm256_add_epi32(n[k], SET(1)), SET(255)), 24);
                    _mm256_store_si256((__m256i *)(void *)(now + 8 * k), _mm256_or_si256(_mm256_or_si256(np, nh), nn));
                    const __m256i old_ip = _mm256_and_si256(ip[k], low), new_p = _mm256_add_epi32(old_ip, _mm256_and_si256(_mm256_srai_epi32(_mm256_sub_epi32(vy, old_ip), 7), some[k]));
                    _mm256_storeu_si256((__m256i *)(void *)p12, _mm256_srli_epi32(new_p, 4));
                    _mm256_storeu_si256((__m256i *)(void *)new_ip, _mm256_or_si256(new_p, _mm256_slli_epi32(pick(sch_stretch, 2, p12, COUNT(k)), 16)));
                    for (int i = 0; i < COUNT(k); i++) if (MIX_FULL != 1 || !k || i != 1 || na == 10) maps[map_to[8 * k + i]] = new_ip[i];
                }
                const i32 right = -(mbit == bit);
                pm += (((right & 65535) - pm) >> 7) & agrees;
                agrees &= right;
                node = node * 2 + bit;
                c0 = c0 * 2 + (u32)bit;
            }
            /* the four used slots go back to their buckets */
            const u32 r4 = (c0 & 15) >> 1 | 8, r3 = r4 >> 1, r2 = r4 >> 2;
#define BACK(i) do { u32 *const q = slots + place[i]; q[1] = rows[1][i]; q[r2] = rows[r2][i]; q[r3] = rows[r3][i]; q[r4] = rows[r4][i]; } while (0)
            for (int i = 0; i < na; i++) BACK(i);
            BACK(8 * (VECS - 1) + COUNT(VECS - 1) - 1);
#undef BACK
        }
#undef SET
#undef BUCKET_OF
#undef CLAMP
