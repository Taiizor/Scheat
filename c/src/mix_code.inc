/* Body of the coding loop. Included by mix.c once per context set (MIX_FULL: 0, 1, 2)
 * and instruction set; the instruction set never changes the result. */
/* Mixer inputs: two per context, two for order 0, match, bias; in groups of eight like the vectors */
#if MIX_FULL == 2
#define LANES 32                /* 14 contexts */
#define LANE1(i) ((i) < 8 ? (i) : (i) + 8)
#define LANE2(i) ((i) < 8 ? (i) + 8 : (i) + 16)
#define LANE_O0 22
#elif MIX_FULL
#define LANES 24                /* 9 or 10 */
#define LANE1(i) ((i) < 8 ? (i) : (i) + 8)
#define LANE2(i) ((i) < 8 ? (i) + 8 : (i) + 12)
#define LANE_O0 18
#else
#define LANES 16                /* 6 */
#define LANE1(i) (i)
#define LANE2(i) ((i) + 8)
#define LANE_O0 6
#endif
#define LANE_O0B (LANES == 24 ? 22 : LANE_O0 + 8)
MIX_SCOPE void MIX_NAME(Mix *m, Rc *c, u8 *s, size_t a, size_t end, u32 par) {
    const u32 mask = m->tab_mask, row = par & 16383;
    const size_t bpp = par < PAR_CODE ? PIX_BPP[par >> 14] : 0;
    const int mode = par >= PAR_CODE ? 4 : bpp ? 3 : par < 2 ? (int)par : 2; /* text, binary, records, pixels, code */
    const int set = mode == 4 ? 3 : mode;                           /* code borrows the weights for pixels */
    enum { full = MIX_FULL };
    const int na = full == 2 ? 14 : !full ? 6 : mode ? 10 : 9;      /* active contexts */
    const int nord = full ? (mode || full == 2 ? 6 : 5) : mode == 2 ? 2 : mode == 3 ? 6 : 4; /* plain orders come first */
    u32 (*ind)[256][4] = m->ind[set];
    size_t off[24];
    const int noff = bpp ? pix_offsets(off, row, bpp) : 0;
    const size_t lim = a;                                   /* pixels: start of the image */
    u64 c8 = last8(s, a);
    u32 word = m->word, prev = m->prev, prev2 = m->prev2;
    size_t line = m->line, line2 = m->line2, mptr = m->mptr;
    int mlen = m->mlen;
    u32 mhist = m->mhist;
    const int skip = m->skip;
    double pd = 0;
    i32 pd32 = 0, slope = 0;
    Rls *ir = NULL;
    X86 x86 = { { 0 }, 0, 0, 0, 0 };
    Arm arm;
    if (mode == 4) memset(&arm, 0, sizeof arm);

#if MIX_AVX2
#if MIX_FULL
#define VECS 2
#define COUNT(k) ((k) ? MIX_FULL == 2 ? 7 : 3 : 8)          /* lanes in use, with order 0 */
#define CONTEXTS(k) ((k) ? MIX_FULL == 2 ? 6 : 2 : 8)       /* and without */
#else
#define VECS 1
#define COUNT(k) 7
#define CONTEXTS(k) 6
#endif
    const __m256i zero = _mm256_setzero_si256(), low = _mm256_set1_epi32(0xffff), lane = _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7);
    u32 *const slots = (u32 *)(void *)m->tab[0];            /* a bucket: the tag, then 15 slots; at the end, order 0 */
    u32 *const maps = &ind[0][0][0];
    const int per_ctx = (int)(mask + 1) * 16, order0_at = (int)((u32 *)(void *)m->order0 - slots), orders = (1 << nord) - 1;
    __m256i tab_at[VECS], map_at[VECS], live[VECS], ours[VECS];         /* where the table and the map of a context begin; lanes in use */
    const __m256i order0_lane = _mm256_cmpeq_epi32(lane, _mm256_set1_epi32(MIX_FULL == 1 ? 2 : 6));
    for (int k = 0; k < VECS; k++) {
        const __m256i i = _mm256_add_epi32(lane, _mm256_set1_epi32(8 * k)), order0 = k == VECS - 1 ? order0_lane : zero;
        ours[k] = _mm256_cmpgt_epi32(_mm256_set1_epi32(na), i);
        live[k] = _mm256_or_si256(ours[k], order0);
        /* lanes that are not used read, but do not write, the two buckets behind order 0 */
        tab_at[k] = _mm256_blendv_epi8(_mm256_set1_epi32(order0_at + 18 * 16), _mm256_blendv_epi8(_mm256_mullo_epi32(i, _mm256_set1_epi32(per_ctx)), _mm256_set1_epi32(order0_at), order0), live[k]);
        map_at[k] = _mm256_and_si256(_mm256_slli_epi32(_mm256_blendv_epi8(i, _mm256_set1_epi32(MIX_CTX), order0), 10), live[k]);
    }
#endif
    for (size_t pos = a; pos < end; pos++) {
        /* ---- contexts for this byte ---- */
        const u32 c4 = (u32)c8, c1 = c4 & 255;
        const u32 mh = (u32)((c8 & 0xffffffffffffull) * 0x9E3779B97F4A7C15ull >> m->mm_shift);
        PREFETCH(&m->mm[mh]);
        if (mode == 4 && par & 4 && !(((u32)pos - par) & 3)) { /* the last four bytes were an instruction */
            for (int i = 3; i; i--) arm.w[i] = arm.w[i - 1];
            arm.w[0] = c4;
            arm.same2[c4 >> 24] = arm.same[c4 >> 24];
            arm.same[c4 >> 24] = c4;
        }
        u32 h[16] = { 0 }, col = 0, near1 = c1, ch, next = 0;    /* next: what follows the match */
        Guess guess = { 0 };
        if (skip && mhist) { /* follow the match, even after a mistake */
            const int ok = s[mptr++] == c1;
            mhist = (mhist * 2 + (u32)ok) & 255;
            mlen = ok ? mlen + (mlen < 65535) : 0;
            if (mhist && mode != 3) {
                ch = next = s[mptr];
                sure_guess(&m->sure, &guess, mlen, mhist, c4, word, ch);
                if (guess.p >= SURE) {
                    const int yes = rc_bit(c, (u32)guess.p, c->mode == RC_DEC ? 0 : s[pos] == ch);
                    sure_learn(&guess, yes);
                    guess.p = 0;
                    if (yes) goto known;
                }
            }
        }
#define ORDER(n) ((u32)((((n) == 8 ? c8 : c8 & ((1ull << (8 * (n) & 63)) - 1)) + 1) * 0x9E3779B97F4A7C15ull >> 32) + (n))
        if (mode == 0) {
            const u32 wh = word * 0x2F0B4C47u;
            size_t lc = pos - line, u = line2 + lc;         /* same column, previous line */
            const u32 up = u < line && lc < 4096 ? s[u] : 0;
            const u32 up1 = u + 1 < line && lc < 4096 ? s[u + 1] : 0;
            (void)up1;
            if (lc > 255) lc = 255;
            const u32 table = (up << 8 | c1) * 0x5BD1E995u + (u32)lc * 0x2C9277B5u + 9;
            if (full == 2) {
                for (int i = 0; i < 6; i++) h[i] = ORDER(i + 1);
                h[6] = wh + c1 * 0x3D4D51CBu + 77;
                h[7] = wh ^ (prev * 0x5BD1E995u + 991);
                h[8] = wh ^ (prev2 * 0x6F4F2A35u + 1777);
                h[9] = table;
                h[10] = ORDER(8);
                h[11] = (wh ^ (prev * 0x5BD1E995u + 313)) + prev2 * 0x2C9277B5u;
                h[12] = (c4 & 0xffff00) * 0x2F0B4C47u + 1;
                h[13] = (up << 16 | up1 << 8 | c1) * 0x3D4D51CBu + (c4 >> 8 & 255) * 0x5BD1E995u + 21;
            } else if (full) {
                h[0] = ORDER(1); h[1] = ORDER(2); h[2] = ORDER(3); h[3] = ORDER(4); h[4] = ORDER(6);
                h[5] = wh ^ (prev2 * 0x6F4F2A35u + 1777);
                h[6] = wh + c1 * 0x3D4D51CBu + 77;
                h[7] = wh ^ (prev * 0x5BD1E995u + 991);
                h[8] = table;
            } else {
                h[0] = ORDER(2); h[1] = ORDER(3); h[2] = ORDER(4); h[3] = ORDER(6);
                h[4] = wh ^ (prev * 0x5BD1E995u + 991);
                h[5] = table;
            }
        } else if (mode == 1) {
            const u32 x0 = (c4 & 0xffff00) * 0x2F0B4C47u + 1, x2 = (c4 & 0xf0f0f0f0) * 0x5BD1E995u + 3;
            if (full) {
                for (int i = 0; i < 6; i++) h[i] = ORDER(i + 1);
                h[6] = x0;
                h[7] = (c4 & 0xff00ff00) * 0x3D4D51CBu + 2;
                h[8] = x2;
                h[9] = (c4 >> 16) * 0x2C9277B5u + 4;
                if (full == 2) {
                    h[10] = ORDER(8);
                    h[11] = (c4 & 0xffffff00) * 0x6F4F2A35u + 5;
                    h[12] = (u32)(pos & 3) * 0x3D4D51CBu + c1 * 0x2F0B4C47u + (c4 >> 24) * 0x5BD1E995u + 6;
                    h[13] = (u32)((c8 & 0x00ff00ff00ff00ffull) * 0x9E3779B97F4A7C15ull >> 32) + 7;
                }
            } else {
                for (int i = 0; i < 4; i++) h[i] = ORDER(i + 1);
                h[4] = x0;
                h[5] = x2;
            }
        } else if (mode == 2) {
            const u32 up = pos >= row ? s[pos - row] : 0, up2 = pos >= 2 * (size_t)row ? s[pos - 2 * (size_t)row] : 0;
            col = (u32)(pos % row);
            const int k = full ? 6 : 2;
            if (full) for (int i = 0; i < 6; i++) h[i] = ORDER(i + 1);
            else { h[0] = ORDER(2); h[1] = ORDER(3); }
            h[k] = (up << 8 | c1) * 0x2F0B4C47u + 5;
            h[k + 1] = (up << 8 | up2) * 0x3D4D51CBu + 6;
            h[k + 2] = (col << 8 | c1) * 0x5BD1E995u + 7;
            h[k + 3] = (col << 8 | up) * 0x2C9277B5u + 8;
            if (full == 2) {
                const u32 upl = pos > row ? s[pos - row - 1] : 0, upr = row > 1 && pos >= row ? s[pos - row + 1] : 0;
                h[10] = (up << 16 | upl << 8 | c1) * 0x6F4F2A35u + 12;
                h[11] = (col << 16 | up << 8 | up2) * 0x9E3779B1u + 13;
                h[12] = (up << 16 | upr << 8 | c1) * 0x2545F491u + 14;
                h[13] = (col << 8 | (c4 >> 8 & 255)) * 0x85EBCA6Bu + 15;
            }
        } else if (mode == 4) {
#define CTX(key, x, i) ((((key) ^ ((u32)(x) + (i) * 0x1000193u) * 0x85EBCA6Bu) * 0x6F4F2A35u) + (i))
            if (par & 4) { /* ARM64, opcodes first */
                const u32 j = ((u32)pos - par) & 3, now = j ? c4 & ((1u << (8 * j)) - 1) : 0; /* this instruction so far */
                const u32 w1 = arm.w[0], w2 = arm.w[1], op1 = w1 >> 24, sh = 24 - 8 * j;
                const u32 op = j ? now >> (8 * (j - 1)) : 256, same = j ? arm.same[op] : 0, same2 = j ? arm.same2[op] : 0;
                const u32 k = (now + 1) * 0x9E3779B1u + j * 0x2F0B4C47u, kop = (op + 1) * 0x85EBCA6Bu + j * 0x2F0B4C47u;
                const u32 x8 = CTX(k, op1 << 8 | (w1 & 31), 9), x17 = CTX(k, op1 << 24 | (w2 >> 24) << 16 | (arm.w[2] >> 24) << 8 | arm.w[3] >> 24, 18);
                const u32 x19 = CTX(kop, w1, 20), x22 = CTX(kop, same >> sh & 255, 23), x24 = CTX(kop, (w1 >> sh & 255) << 8 | (w2 >> sh & 255), 25);
                if (full) {
                    h[0] = CTX(0, c1 | j << 8, 35);
                    h[1] = CTX(k, (w1 >> 21) << 11 | w2 >> 21, 13);
                    h[2] = x24; h[3] = x8; h[4] = x19; h[5] = x17;
                    h[6] = CTX(k, same2 * 0x3D4D51CBu ^ same, 38);
                    h[7] = k;
                    h[8] = CTX(kop, (w1 & 31) << 5 | (w2 & 31), 21);
                    h[9] = x22;
                    if (full == 2) {
                        h[10] = CTX(kop, (w1 & 0x3ff) | op1 << 16, 22);
                        h[11] = CTX(kop, (same >> sh & 255) << 8 | (same2 >> sh & 255), 24);
                        h[12] = CTX(k, w2, 10);
                        h[13] = CTX(k, w1 & 0xffe0001f, 12);
                    }
                } else { h[0] = x22; h[1] = x19; h[2] = x8; h[3] = x17; h[4] = k; h[5] = x24; }
                near1 = j ? op : op1;
                col = j << 6 | near1 >> 2;
            } else {
                const u32 part = (u32)x86.state | (x86.state >= X_OFFSET ? (u32)x86.left << 3 : 0), *in = x86.insn;
                const u32 k = (x86.hash + 1) * 0x9E3779B1u + part * 0x2F0B4C47u, kop = ((in[0] >> 8) + 1) * 0x85EBCA6Bu + part * 0x3D4D51CBu;
                const u32 x33 = CTX(k, ((in[1] >> 16) * 0x3D4D51CBu ^ in[2] >> 16) * 0x2C9277B5u ^ in[3] >> 16 ^ (in[4] >> 16) * 0x6F4F2A35u, 34);
                const u32 x27 = CTX(part, c1, 28), x17 = (c4 & 0xffff00) * 0x2F0B4C47u + 1, x1 = CTX(k, in[1] >> 16, 2), x22 = CTX(kop, in[1], 23);
                if (full) {
                    h[0] = (c4 >> 16) * 0x2C9277B5u + 4;
                    h[1] = x33;
                    h[2] = CTX(part, c4 & 0xffff, 26);
                    h[3] = x27;
                    h[4] = CTX(k, in[2], 8);
                    h[5] = x1; h[6] = x22;
                    h[7] = CTX(k, in[1] * 0x3D4D51CBu ^ in[2], 5);
                    h[8] = x17; h[9] = k;
                    if (full == 2) {
                        h[10] = CTX(kop, c4 & 0xffff, 33);
                        h[11] = ORDER(2);
                        h[12] = ORDER(8);
                        h[13] = CTX(k, in[1] & 0xff00, 29);
                    }
                } else { h[0] = x33; h[1] = x27; h[2] = x17; h[3] = x1; h[4] = k; h[5] = x22; }
                near1 = col = (u32)x86.state << 5 | c1 >> 3;
            }
#undef CTX
        } else {
            const u32 plane = (u32)(pos % bpp);
            ir = &m->ir[plane];
            pd = pix_predict(ir, s, pos, lim, off, noff);
            pd32 = (i32)(pd * 32 + 0.5);
#define PX(o) (pos >= lim + (o) ? (u32)s[pos - (o)] : 0u)
            const u32 w = PX(bpp), n = PX(row), nw = PX(row + bpp), ne = PX(row - bpp), p1 = PX(1), p2 = PX(2), pr = (u32)(pd + 0.5);
#undef PX
            i32 gr = (i32)(w + n) - (i32)nw;
            gr = gr < 0 ? 0 : gr > 255 ? 255 : gr;
            const int ea = pos >= lim + row + bpp ? pix_energy(m->ierr, pos, row, bpp) : 64;
            slope = 13107200 / (8 * ea + 30);
            const u32 eq = ea < 4 ? 0 : ea < 10 ? 1 : ea < 20 ? 2 : ea < 36 ? 3 : ea < 60 ? 4 : ea < 100 ? 5 : ea < 180 ? 6 : 7;
            u32 e1 = (u32)m->ierr[(pos - 1) & (PIX_ERR - 1)] >> 2;
            if (e1 > 31) e1 = 31;
            const u32 v1 = pr << 3 | eq, v3 = w << 16 | n << 8 | nw, v5 = p1 << 16 | p2 << 8 | n, v6 = pr << 8 | e1 << 3 | eq >> 1, v7 = (u32)gr << 3 | eq, v8 = n << 8 | ne;
            if (full) {
                h[0] = pr; h[1] = v1; h[2] = w << 8 | n; h[3] = v3; h[4] = (w << 24 | n << 16 | nw << 8 | ne) * 0x2F0B4C47u;
                h[5] = v5; h[6] = v6; h[7] = v7; h[8] = v8; h[9] = p1 << 8 | w;
                if (full == 2) {
                    const u32 nn = pos >= lim + 2 * (size_t)row ? s[pos - 2 * (size_t)row] : 0, ww = pos >= lim + 2 * bpp ? s[pos - 2 * bpp] : 0;
                    h[10] = (pr << 8 | w) + (1u << 24); h[11] = (pr << 8 | n) + (2u << 24); h[12] = (n << 16 | nn << 8 | ne) + (3u << 24); h[13] = (w << 16 | ww << 8 | (u32)gr) + (4u << 24);
                }
            } else { h[0] = v1; h[1] = v3; h[2] = v5; h[3] = v6; h[4] = v7; h[5] = v8; }
            for (int i = 0; i < na; i++) h[i] = (h[i] ^ plane << 28) * 0x9E3779B1u + (u32)i * 0x5BD1E995u + 11;
            col = pr;
        }
#undef ORDER

        for (int i = 0; i < na; i++) PREFETCH_BUCKET(m, i, h[i], mask);

        /* ---- long match: where did the last six bytes occur before? ---- */
        if (skip) {
            if (mlen < MATCH_MIN && pos >= MATCH_MIN && m->mm[mh]) { /* a better one? */
                const size_t at = m->mm[mh];
                int l = 0;
                while (l < 32 && (size_t)l < at && s[at - 1 - (size_t)l] == s[pos - 1 - (size_t)l]) l++;
                if (l >= MATCH_MIN) { mptr = at; mlen = l; mhist = 255; }
            }
        } else if (mlen > 0 && s[mptr] == c1) { mptr++; if (mlen < 65535) mlen++; }
        else mlen = 0;
        if (pos >= MATCH_MIN) {
            if (!skip && !mlen && m->mm[mh]) {
                mptr = m->mm[mh];
                while (mlen < 400 && (size_t)mlen < mptr && s[mptr - 1 - (size_t)mlen] == s[pos - 1 - (size_t)mlen]) mlen++;
                if (mlen < MATCH_MIN) mlen = 0;
            }
            m->mm[mh] = (u32)pos;
        }
        const int found = skip ? mhist != 0 : mlen > 0;
        const int ml = found && !mlen ? 41 + (int)(mhist >> 1 & 1) : mlen < 16 ? mlen : mlen < 32 ? 16 + (mlen - 16) / 4 : mlen < 400 ? 20 + mlen / 32 : 40;
        const int mq = mlen < 16 ? 1 : mlen < 32 ? 2 : 3;
        const u32 expect = found ? s[mptr] | 256u : 0;

        const i32 lr = (i32)(393 + 5369856 / (4096 + m->seen));
        if (m->seen < 1u << 30) m->seen++;
#if MIX_FULL
        i32 (*wbs)[MIX_IN] = mode >= 3 ? &m->w_pix[col * 8] : mode == 2 ? &m->w_col[(col & 255) * 8] : &m->w_c1[c1 * 8];
        const u32 o3 = (c4 & 0xffffff) * 0x9E3779B1u >> 16;
#endif
        const u32 o1 = mode == 3 ? col : near1;
        u32 c0 = 1;
        const int byte = c->mode == RC_DEC ? 0 : s[pos];

        i32 agrees = found ? -1 : 0, pm = m->mm_p[ml];   /* does the predicted byte agree so far? How sure is that? */
#if MIX_AVX2
#include "mix_avx2.inc"
#else
        Bucket *cur[MIX_CTX];
        for (int b = 7; b >= 0; b--) {
            i32 *row1 = m->apm1[c0 | o1 << 8];
            PREFETCH(row1 + 4);
            PREFETCH(row1 + 20);
#if MIX_FULL
            i32 *row2 = m->apm2[(o3 ^ (c0 * 0x9D5u)) & 0xffff];
            PREFETCH(row2 + 4);
            PREFETCH(row2 + 20);
#endif
            if (b == 7 || b == 3) {
                if (b == 3) for (int i = 0; i < na; i++) {
                    h[i] += c0 * 0x6F4F2A35u;
                    PREFETCH_BUCKET(m, i, h[i], mask);
                }
                for (int i = 0; i < na; i++) cur[i] = find_bucket(m->tab[i], mask, h[i]);
            }
            const int node = b >= 4 ? (int)c0 - 1 : (int)((1u << (3 - b)) | (c0 & ((1u << (3 - b)) - 1))) - 1;

            /* 1. every context predicts */
            Slot *sl[MIX_CTX];
            u32 *ip[MIX_CTX];
            i32 in[LANES] = { 0 };
            int seen = 0;
            for (int i = 0; i < na; i++) {
                Slot *q = sl[i] = &cur[i]->s[node];
                const int n = q->n;
                ip[i] = &ind[i][q->hist][mix_class[n]];
                in[LANE1(i)] = stretch16(q->p) * mix_confidence[n] >> 2;
                in[LANE2(i)] = (i32)*ip[i] >> 16 & -(n != 0);
            }
            for (int i = 0; i < nord; i++) seen |= (sl[i]->n != 0) << i;
            seen = mix_bits_used[seen];
            const int mbit = (int)(expect >> b) & 1, ms = mq & agrees;
            Slot *q0 = &m->order0[b >= 4 ? 0 : (c0 >> (3 - b)) - 15].s[node];
            u32 *ip0 = &ind[MIX_CTX][q0->hist][mix_class[q0->n]];
            if (mode == 3) {
                const int v = (int)(c0 << (b + 1) & 255);
                in[LANE_O0] = stretch16(logistic_bit(v, 1 << b, pd32, slope));
                in[LANE_O0B] = stretch16(logistic_bit(v, 1 << b, pd32, slope * 2 / 5));
            } else {
                in[LANE_O0] = stretch16(q0->p) * mix_confidence[q0->n] >> 2;
                in[LANE_O0B] = q0->n ? (i32)*ip0 >> 16 : 0;
            }
            in[LANE_O0 + 1] = ((stretch16((u32)pm) ^ (mbit - 1)) - (mbit - 1)) & agrees;
            in[LANES - 1] = 77;

            /* 2. a small gated network combines them */
            i32 *wa = m->w_c0[set][c0], *wc = m->w_state[set][seen * 32 + ms * 8 + b];
            const i32 da = dot(wa, in, LANES), dc = dot(wc, in, LANES);
            i32 *w2 = m->w_final[set][ms * 256 + (int)c0];
#if MIX_FULL
            i32 *wb = wbs[b];
            const i32 db = dot(wb, in, LANES);
            const i64 st64 = ((i64)da * w2[0] + (i64)db * w2[1] + (i64)dc * w2[2]) >> 16;
#else
            const i64 st64 = ((i64)da * w2[0] + (i64)dc * w2[2]) >> 16;
#endif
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
            const i32 y = bit ? 65535 : 0;
            const i64 e2 = y - p0;
            w2[0] = clamp_w2(w2[0] + ((e2 * da) >> 23));
            w2[2] = clamp_w2(w2[2] + ((e2 * dc) >> 23));
            train(wa, in, (y - squash14(da)) * lr >> 10, LANES);
            train(wc, in, (y - squash14(dc)) * lr >> 10, LANES);
            *a1 += ((bit << 22) - *a1) >> 6;
#if MIX_FULL
            w2[1] = clamp_w2(w2[1] + ((e2 * db) >> 23));
            train(wb, in, (y - squash14(db)) * lr >> 10, LANES);
            *a2 += ((bit << 22) - *a2) >> 6;
#endif
            for (int i = 0; i < na; i++) {
                map_update(ip[i], y, sl[i]->n);
                slot_update(sl[i], bit);
            }
            map_update(ip0, y, q0->n);
            slot_update(q0, bit);
            const i32 right = -(mbit == bit);
            pm += (((right & 65535) - pm) >> 7) & agrees;
            agrees &= right;
            c0 = c0 * 2 + (u32)bit;
        }
#endif
        m->mm_p[ml] = (u16)pm;

        ch = c0 & 255;
        if (guess.p) sure_learn(&guess, ch == next);

        /* ---- update the history ---- */
    known:
        if (c->mode == RC_DEC) s[pos] = (u8)ch;
        if (mode == 3) {
            const int d = (int)ch - (int)col;
            m->ierr[pos & (PIX_ERR - 1)] = (u16)(d < 0 ? -d : d);
            rls_update(ir, ch - pd);
        }
        if (mode == 4 && !(par & 4)) x86_next(&x86, (u32)c8 >> 8 & 255, c1, ch, par & 1, mix_one, mix_two, mix_address);
        c8 = c8 << 8 | ch;
        const u32 letter = mix_letters[ch], ends = (u32)0 - (u32)(!letter && word);     /* without branches */
        prev2 ^= (prev2 ^ prev) & ends;
        prev ^= (prev ^ word) & ends;
        word = (word + letter + 1) * 0x2C9277B5u & ((u32)0 - (u32)(letter != 0));
        if (ch == 10) { line2 = line; line = pos + 1; }
    }
    m->word = word;
    m->prev = prev;
    m->prev2 = prev2;
    m->line = line;
    m->line2 = line2;
    m->mptr = mptr;
    m->mlen = mlen;
    m->mhist = mhist;
}
#undef LANES
#undef LANE1
#undef LANE2
#undef LANE_O0
#undef LANE_O0B
#undef MIX_FULL
#undef MIX_NAME
#undef MIX_SCOPE
#undef MIX_AVX2
#undef VECS
#undef COUNT
#undef CONTEXTS
