// The bits of one byte with AVX2: the same calculation as Mix.CodeByte, for eight contexts at a time (mix_avx2.inc).
// Copyright (c) 2026 Taiizor. MIT License.
using System;
using System.Runtime.CompilerServices;
using System.Runtime.Intrinsics;
using System.Runtime.Intrinsics.X86;
using static Scheat.Common;
using static Scheat.Tables;

namespace Scheat;

internal sealed unsafe partial class Mix
{
    /* places in the scratch area, in bytes */
    private const int ROWS = 0;                     /* uint [16][16]: the current buckets, one row per slot */
    private const int PLACE = ROWS + 1024;          /* uint* [16]: where they are */
    private const int TAGS = PLACE + 128;           /* uint [8], and seven more like it: */
    private const int OFFSETS = TAGS + 32, NEWS = OFFSETS + 32, INDEX = NEWS + 32, VALUES = INDEX + 32;
    private const int MAP_TO = VALUES + 32;         /* int [16]: entries of the history maps */
    private const int DUMMY = MAP_TO + 64;          /* two buckets for lanes that are not used, */
    private const int NOWHERE = DUMMY + 128;        /* and one for writes that are not wanted */
    private const int SCRATCH_SIZE = NOWHERE + 64;

    /// <summary>What stays the same for a whole segment: where the lanes find their tables.</summary>
    private struct LaneState
    {
        public Vector256<uint> Mask0, Mask1;        /* buckets per context - 1; 0 if the lane has none */
        public Vector256<int> Live0, Live1;         /* is the lane in use? */
        public Vector256<int> Map0, Map1;           /* first entry in the history maps */
    }

    /// <summary>Order 0 is the lane behind the last context.</summary>
    private static int Order0Lane<TSet>() where TSet : struct, ISet => TSet.FULL == 1 ? 10 : TSet.FULL == 2 ? 14 : 6;

    private void PrepareLanes<TSet>(ref ByteState x, out LaneState l) where TSet : struct, ISet
    {
        uint* mask = stackalloc uint[16];
        int* live = stackalloc int[16], map = stackalloc int[16];
        for (int i = 0; i < 16; i++)
        {
            bool context = i < x.Na, order0 = i == Order0Lane<TSet>();
            mask[i] = context ? _tabMask : 0;
            live[i] = context || order0 ? -1 : 0;
            map[i] = context ? i << 10 : order0 ? MIX_CTX << 10 : 0;
            if (!context) x.Tab[i] = (uint*)(_core.P + SCRATCH + DUMMY);
        }
        l.Mask0 = Vector256.Load(mask);
        l.Mask1 = Vector256.Load(mask + 8);
        l.Live0 = Vector256.Load(live);
        l.Live1 = Vector256.Load(live + 8);
        l.Map0 = Vector256.Load(map);
        l.Map1 = Vector256.Load(map + 8);
    }

    /// <summary>Four values of 4 bytes at t + size * at[i]; three if n is 3. Single loads are often faster than a gather
    /// instruction.</summary>
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static Vector128<int> Pick4(byte* t, int size, int* at, int n)
    {
        Vector128<int> v = Sse2.LoadScalarVector128((int*)(t + (nint)at[0] * size));
        v = Sse41.Insert(v, *(int*)(t + (nint)at[1] * size), 1);
        v = Sse41.Insert(v, *(int*)(t + (nint)at[2] * size), 2);
        return n > 3 ? Sse41.Insert(v, *(int*)(t + (nint)at[3] * size), 3) : v;
    }
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static Vector256<int> Pick(void* t, int size, int* at, int n) =>
        n > 4 ? Vector256.Create(Pick4((byte*)t, size, at, 4), Pick4((byte*)t, size, at + 4, n - 4)) : Pick4((byte*)t, size, at, n).ToVector256();

    /// <summary>FindBucket for eight contexts at once, without branches, and the buckets as rows. n: lanes in use, with
    /// order 0, if it is among them; then contexts is one less.</summary>
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static void Buckets(byte* scratch, int k, uint** tab, uint* order0, Vector256<uint> h, Vector256<uint> mask, int n, int contexts)
    {
        uint** at = (uint**)(scratch + PLACE) + 8 * k;
        uint* tag = (uint*)(scratch + TAGS), offset = (uint*)(scratch + OFFSETS);
        int* news = (int*)(scratch + NEWS);
        Vector256<uint> index = (h * Vector256.Create(0x9E3779B1u)) >>> 7 & mask, chk = (h * Vector256.Create(0x85EBCA6Bu)) >>> 16 | Vector256.Create(1u);
        (index & ~Vector256.Create(1u)).Store(offset);
        for (int i = 0; i < 8; i++) at[i] = tab[i] + (nuint)offset[i] * 16;
        /* tag and first slot of both places */
        Vector256<float> e0 = Heads(at, 0), e2 = Heads(at + 2, 0), f0 = Heads(at, 16), f2 = Heads(at + 2, 16);
        Vector256<uint> te = Avx.Shuffle(e0, e2, 0x88).AsUInt32(), se = Avx.Shuffle(e0, e2, 0xdd).AsUInt32();
        Vector256<uint> to = Avx.Shuffle(f0, f2, 0x88).AsUInt32(), so = Avx.Shuffle(f0, f2, 0xdd).AsUInt32();
        Vector256<uint> odd = Vector256<uint>.Zero - (index & Vector256.Create(1u));    /* all ones if that is the first place */
        Vector256<uint> ta = Avx2.BlendVariable(te, to, odd), tb = Avx2.BlendVariable(to, te, odd);
        Vector256<int> na = (Avx2.BlendVariable(se, so, odd) >>> 24).AsInt32(), nb = (Avx2.BlendVariable(so, se, odd) >>> 24).AsInt32();
        Vector256<uint> ha = Avx2.CompareEqual(ta, chk), hb = Avx2.CompareEqual(tb, chk);
        Vector256<uint> evict = Avx2.AndNot(Avx2.CompareEqual(ta, Vector256<uint>.Zero), Avx2.CompareEqual(tb, Vector256<uint>.Zero) | Avx2.CompareGreaterThan(na, nb).AsUInt32());
        Vector256<uint> second = Avx2.AndNot(ha, hb | evict);       /* evict the less used one */
        ((odd ^ second) & Vector256.Create(16u)).Store(offset);
        chk.Store(tag);
        (~(ha | hb)).AsInt32().Store(news);
        /* new buckets are written over the old ones; the others lead to a place nobody reads */
        byte* nowhere = scratch + NOWHERE;
        Vector256<uint> fresh = Vector256.Create(SLOT_NEW);
        for (int i = 0; i < contexts; i++)
        {
            at[i] += offset[i];
            uint* q = (uint*)(nowhere + (((byte*)at[i] - nowhere) & (nint)news[i]));
            Avx2.Blend(fresh, Sse2.LoadScalarVector128(tag + i).ToVector256(), 1).Store(q);
            fresh.Store(q + 8);
        }
        if (contexts < n) at[contexts] = order0;
        uint* rows = (uint*)(scratch + ROWS) + 8 * k;
        for (int i = 0; i < 16; i += 4)
        {
            Vector256<uint> q0, q1, q2, q3;
            if (n > 4)
            {
                q0 = Vector256.Create(Vector128.Load(at[0] + i), Vector128.Load(at[4] + i));
                q1 = Vector256.Create(Vector128.Load(at[1] + i), Vector128.Load(at[5] + i));
                q2 = Vector256.Create(Vector128.Load(at[2] + i), Vector128.Load(at[6] + i));
                q3 = Vector256.Create(Vector128.Load(at[3] + i), Vector128.Load(at[7] + i));
            }
            else
            {
                q0 = Vector128.Load(at[0] + i).ToVector256();
                q1 = Vector128.Load(at[1] + i).ToVector256();
                q2 = Vector128.Load(at[2] + i).ToVector256();
                q3 = Vector256<uint>.Zero;
            }
            Vector256<ulong> u0 = Avx2.UnpackLow(q0, q1).AsUInt64(), u1 = Avx2.UnpackHigh(q0, q1).AsUInt64(), u2 = Avx2.UnpackLow(q2, q3).AsUInt64(), u3 = Avx2.UnpackHigh(q2, q3).AsUInt64();
            Avx2.UnpackLow(u0, u2).AsUInt32().Store(rows + i * 16);
            Avx2.UnpackHigh(u0, u2).AsUInt32().Store(rows + (i + 1) * 16);
            Avx2.UnpackLow(u1, u3).AsUInt32().Store(rows + (i + 2) * 16);
            Avx2.UnpackHigh(u1, u3).AsUInt32().Store(rows + (i + 3) * 16);
        }
    }
    /// <summary>The first two numbers of four buckets: 0, 1, 4 and 5.</summary>
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static Vector256<float> Heads(uint** at, int offset) => Vector256.Create(
        Sse2.UnpackLow(Sse2.LoadScalarVector128((ulong*)(at[0] + offset)), Sse2.LoadScalarVector128((ulong*)(at[1] + offset))),
        Sse2.UnpackLow(Sse2.LoadScalarVector128((ulong*)(at[4] + offset)), Sse2.LoadScalarVector128((ulong*)(at[5] + offset)))).AsSingle();

    /// <summary>The next buckets: one of two for every context.</summary>
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static void PrefetchNext(byte* scratch, uint** tab, Vector256<uint> h, Vector256<uint> mask, uint c0, int contexts)
    {
        uint* offset = (uint*)(scratch + OFFSETS), second = (uint*)(scratch + INDEX);
        Vector256<uint> n0 = h + Vector256.Create(c0 * 2 * 0x6F4F2A35u), even = mask & ~Vector256.Create(1u);
        ((n0 * Vector256.Create(0x9E3779B1u)) >>> 7 & even).Store(offset);
        (((n0 + Vector256.Create(0x6F4F2A35u)) * Vector256.Create(0x9E3779B1u)) >>> 7 & even).Store(second);
        for (int i = 0; i < contexts; i++)
        {
            uint* p = tab[i] + (nuint)offset[i] * 16, q = tab[i] + (nuint)second[i] * 16;
            Sse.Prefetch0(p);
            Sse.Prefetch0(p + 16);
            Sse.Prefetch0(q);
            Sse.Prefetch0(q + 16);
        }
    }

    /// <summary>Every context predicts: twice, from its slot, and from what became of the same history before.</summary>
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static void Predict(byte* scratch, int k, uint* ind, Vector256<uint> slots, Vector256<int> live, Vector256<int> map, int n,
        out Vector256<int> count, out Vector256<int> some, out Vector256<int> ip, out Vector256<int> x1, out Vector256<int> x2)
    {
        int* to = (int*)(scratch + MAP_TO) + 8 * k, at = (int*)(scratch + INDEX);
        count = (slots >>> 24).AsInt32() & live;
        some = Avx2.CompareGreaterThan(count, Vector256<int>.Zero);
        Vector256<int> group = Avx2.CompareGreaterThan(count, Vector256.Create(7)) + Avx2.CompareGreaterThan(count, Vector256.Create(15)) + Avx2.CompareGreaterThan(count, Vector256.Create(39));
        ((slots >>> 14 & Vector256.Create(255u << 2)).AsInt32() - group + map).Store(to);
        (slots >>> 4 & Vector256.Create(0xfffu)).Store((uint*)at);
        ip = Pick(ind, 4, to, n);                                       /* stretch(p) << 16 | p */
        x1 = Avx2.MultiplyAddAdjacent(Pick(Stretch, 2, at, n).AsInt16(), Avx2.Min(count, Vector256.Create(4)).AsInt16()) >> 2;
        x2 = ip >> 16 & some;
    }

    /// <summary>The slots and the history maps learn a bit. y: 65535 if it was 1, else 0.</summary>
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static void Learn(byte* scratch, int k, uint* ind, uint* row, Vector256<uint> slots, Vector256<int> count, Vector256<int> some, Vector256<int> ip, int y, int n, bool all)
    {
        int* to = (int*)(scratch + MAP_TO) + 8 * k, at = (int*)(scratch + INDEX), value = (int*)(scratch + VALUES);
        Vector256<int> low = Vector256.Create(0xffff), vy = Vector256.Create(y), p = slots.AsInt32() & low;
        /* Rate[]: 655360 / (10 n + 16), at least 409 */
        Vector256<float> divisor = Avx.ConvertToVector256Single((count << 3) + (count + count) + Vector256.Create(16));
        Vector256<int> rate = Avx2.Max(Avx.ConvertToVector256Int32WithTruncation(Avx.Divide(Vector256.Create(655360f), divisor)), Vector256.Create(409));
        p += ((vy - p) * rate) >> 16;
        Vector256<uint> history = slots & Vector256.Create(0xff0000u), bit = vy.AsUInt32() & Vector256.Create(1u);
        history = (history + history + (bit << 16)) & Vector256.Create(0xff0000u) | slots & Vector256.Create(0x800000u);
        (p.AsUInt32() | history | (Avx2.Min(count + Vector256.Create(1), Vector256.Create(255)) << 24).AsUInt32()).Store(row + 8 * k);

        Vector256<int> q = ip & low;
        q += (vy - q) >> 7 & some;
        (q >>> 4).Store(at);
        (q | Pick(Stretch, 2, at, n) << 16).Store(value);
        for (int i = 0; i < n; i++) if (all || i != 1) ind[to[i]] = (uint)value[i];
    }

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static Vector256<int> Dot8(int* w, Vector256<int> x) => (Vector256.Load(w) * x) >> 10;
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static void Train8(int* w, Vector256<int> x, Vector256<int> e)
    {
        Vector256<int> v = Vector256.Load(w) + ((x * e + Vector256.Create(8192)) >> 14);
        Avx2.Max(Avx2.Min(v, Vector256.Create(WMAX)), Vector256.Create(-WMAX)).Store(w);
    }
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static void Back(uint** place, uint* rows, int i, uint r2, uint r3, uint r4)
    {
        uint* q = place[i];
        q[1] = rows[16 + i];
        q[r2] = rows[r2 * 16 + (uint)i];
        q[r3] = rows[r3 * 16 + (uint)i];
        q[r4] = rows[r4 * 16 + (uint)i];
    }

    /// <summary>CodeByte with AVX2. No branch depends on the data: a wrong guess of the processor costs more than the
    /// work it saves.</summary>
    [SkipLocalsInit]
    [MethodImpl(MethodImplOptions.NoInlining)]
    private uint CodeByteAvx2<TSet>(Rc c, ref ByteState x, ref LaneState l, int byt) where TSet : struct, ISet
    {
        byte* m = _core.P, scratch = m + SCRATCH;
        uint** tab = x.Tab, place = (uint**)(scratch + PLACE);
        uint* rows = (uint*)(scratch + ROWS), order0 = (uint*)(m + ORDER0);
        int mode = x.Mode, na = x.Na, set = Math.Min(mode, 3), orders = (1 << x.Nord) - 1;
        uint expect = x.Expect;
        uint* ind = (uint*)(m + IND) + set * (MIX_CTX + 1) * 256 * 4;
        int* wbs = null;
        if (TSet.FULL != 0) wbs = mode >= 3 ? (int*)(m + W_PIX) + x.Col * 8 * MIX_IN : mode == 2 ? (int*)(m + W_COL) + (x.Col & 255) * 8 * MIX_IN : (int*)(m + W_C1) + x.C1 * 8 * MIX_IN;
        int* wc0 = (int*)(m + W_C0) + set * 256 * MIX_IN, wstate = (int*)(m + W_STATE) + set * 256 * MIX_IN, wfinal = (int*)(m + W_FINAL) + set * 1024 * 4;
        int* rows1 = (int*)(m + APM1) + ((mode == 3 ? x.Col : x.Near) << 8) * APM_BINS, apm2 = (int*)(m + APM2);
        ushort* mmp = (ushort*)(m + MM_P) + x.Ml;
        int agrees = expect != 0 ? -1 : 0, pm = *mmp;                   /* does the predicted byte agree so far? How sure is that? */
        int n1 = TSet.FULL == 2 ? 7 : 3;                                /* lanes of the second vector */
        Vector256<uint> h0 = Vector256.Load(x.H), h1 = Vector256.Load(x.H + 8);
        Vector128<int> lr = Vector128.Create(x.Lr), sq = Vector128.Create(SQ_MAX), one18 = Vector128.Create(1 << 18);
        uint c0 = 1;

        for (int half = 4; half >= 0; half -= 4)
        {
            uint* o0 = half != 0 ? order0 : order0 + (c0 - 15) * 16;
            if (half == 0)
            {
                Vector256<uint> add = Vector256.Create(c0 * 0x6F4F2A35u);
                h0 += add;
                h1 += add;
            }
            if (TSet.FULL == 0) Buckets(scratch, 0, tab, o0, h0, l.Mask0, 7, 6);
            else
            {
                Buckets(scratch, 0, tab, o0, h0, l.Mask0, 8, 8);
                Buckets(scratch, 1, tab + 8, o0, h1, l.Mask1, n1, n1 - 1);
            }
            uint node = 1;
            for (int b = half + 3; b >= half; b--)
            {
                uint* row = rows + node * 16;
                int* row1 = rows1 + c0 * APM_BINS, row2 = null;
                /* the rows for the next bit: two next to each other, two elsewhere */
                int* next = rows1 + (c0 * 2 & 255) * APM_BINS;
                Sse.Prefetch0(next + 8);
                Sse.Prefetch0(next + 16);
                Sse.Prefetch0(next + 33);
                Sse.Prefetch0(next + 41);
                if (TSet.FULL != 0)
                {
                    uint c2 = c0 * 0x9D5u;
                    row2 = apm2 + ((x.O3 ^ c2) & 0xffff) * APM_BINS;
                    int* next0 = apm2 + ((x.O3 ^ c2 * 2) & 0xffff) * APM_BINS, next1 = apm2 + ((x.O3 ^ (c2 * 2 + 0x9D5u)) & 0xffff) * APM_BINS;
                    Sse.Prefetch0(next0 + 8);
                    Sse.Prefetch0(next0 + 16);
                    Sse.Prefetch0(next1 + 8);
                    Sse.Prefetch0(next1 + 16);
                }
                if (b == 4)
                {
                    PrefetchNext(scratch, tab, h0, l.Mask0, c0, TSet.FULL == 0 ? 6 : 8);
                    if (TSet.FULL != 0) PrefetchNext(scratch, tab + 8, h1, l.Mask1, c0, n1 - 1);
                }

                /* 1. every context predicts */
                Vector256<uint> s0 = Vector256.Load(row), s1 = default;
                Vector256<int> count1 = default, some1 = default, ip1 = default, x11 = default, x21 = default;
                Predict(scratch, 0, ind, s0, l.Live0, l.Map0, TSet.FULL == 0 ? 7 : 8, out Vector256<int> count0, out Vector256<int> some0, out Vector256<int> ip0, out Vector256<int> x10, out Vector256<int> x20);
                if (TSet.FULL != 0)
                {
                    s1 = Vector256.Load(row + 8);
                    Predict(scratch, 1, ind, s1, l.Live1, l.Map1, n1, out count1, out some1, out ip1, out x11, out x21);
                }
                int seen = 32 - System.Numerics.BitOperations.LeadingZeroCount((uint)(Avx.MoveMask(some0.AsSingle()) & orders));
                int mbit = (int)(expect >> b) & 1, ms = x.Mq & agrees, pst = Stretch16(pm), match = ((pst ^ (mbit - 1)) - (mbit - 1)) & agrees;
                if (mode == 3)
                {   /* pixels: the predicted distribution instead of order 0 */
                    int v = (int)(c0 << (b + 1) & 255);
                    Vector256<int> a = Vector256.Create(Stretch16(LogisticBit(v, 1 << b, x.Pd32, x.Slope))), z = Vector256.Create(Stretch16(LogisticBit(v, 1 << b, x.Pd32, x.Slope * 2 / 5)));
                    if (TSet.FULL == 0) { x10 = Avx2.Blend(x10, a, 64); x20 = Avx2.Blend(x20, z, 64); }
                    else if (TSet.FULL == 1) { x11 = Avx2.Blend(x11, a, 4); x21 = Avx2.Blend(x21, z, 4); }
                    else { x11 = Avx2.Blend(x11, a, 64); x21 = Avx2.Blend(x21, z, 64); }
                }

                /* 2. a small gated network combines them: inputs of contexts, order 0, match, bias */
                Vector256<int> i2 = default, i3 = default;
                if (TSet.FULL == 0)
                {
                    x10 = Avx2.Blend(x10, Vector256.Create(match), 128);
                    x20 = Avx2.Blend(x20, Vector256.Create(77), 128);
                }
                else if (TSet.FULL == 1)
                {
                    i2 = Vector256.Create(Avx2.Blend(x11.GetLower(), Vector128.Create(match), 8), Avx2.Blend(x21.GetLower(), Vector128.Create(77), 8));
                }
                else
                {
                    i2 = Avx2.Blend(x11, Vector256.Create(match), 128);
                    i3 = Avx2.Blend(x21, Vector256.Create(77), 128);
                }
                int* wa = wc0 + c0 * MIX_IN, wc = wstate + (seen * 32 + ms * 8 + b) * MIX_IN, wb = null, w2 = wfinal + (ms * 256 + (int)c0) * 4;
                Vector256<int> da = Dot8(wa, x10) + Dot8(wa + 8, x20), dc = Dot8(wc, x10) + Dot8(wc + 8, x20), db = Vector256<int>.Zero;
                if (TSet.FULL != 0)
                {
                    wb = wbs + b * MIX_IN;
                    da += Dot8(wa + 16, i2);
                    db = Dot8(wb, x10) + Dot8(wb + 8, x20) + Dot8(wb + 16, i2);
                    dc += Dot8(wc + 16, i2);
                }
                if (TSet.FULL == 2)
                {
                    da += Dot8(wa + 24, i3);
                    db += Dot8(wb + 24, i3);
                    dc += Dot8(wc + 24, i3);
                }
                Vector256<int> pairs = Avx2.HorizontalAdd(Avx2.HorizontalAdd(da, db), Avx2.HorizontalAdd(dc, Vector256<int>.Zero));
                Vector128<int> dots = pairs.GetLower() + pairs.GetUpper(), final = Vector128.Load(w2), dotsOdd = (dots.AsInt64() >>> 32).AsInt32();
                Vector128<long> both = Sse41.Multiply(dots, final) + Sse41.Multiply(dotsOdd, (final.AsInt64() >>> 32).AsInt32());
                int st = (int)Math.Max(Math.Min((both + Sse2.UnpackHigh(both, both)).ToScalar() >> 16, SQ_MAX), -SQ_MAX);
                int p0 = Squash14(st), p = p0 + ApmGet(row1, st, out int* a1);
                int* a2 = null;
                if (TSet.FULL != 0) p = (3 * p - p0 + 3 * ApmGet(row2, st, out a2)) >> 3;
                else p >>= 1;
                p = Math.Min(Math.Max(p, 1), 65535);

                /* 3. code the bit */
                int bit = c.BitEven((uint)p, byt >> b & 1);

                /* 4. learn from it */
                int y = -bit & 65535;
                Vector128<int> e2 = Vector128.Create(y - p0);
                Vector128<int> even = (Sse41.Multiply(dots, e2) >>> 23).AsInt32(), odd = ((Sse41.Multiply(dotsOdd, e2) >>> 23) << 32).AsInt32();
                Sse41.Max(Sse41.Min(final + Sse41.Blend(even.AsInt16(), odd.AsInt16(), 0xcc).AsInt32(), one18), -one18).Store(w2);
                *a1 += ((bit << 22) - *a1) >> 6;
                if (TSet.FULL != 0) *a2 += ((bit << 22) - *a2) >> 6;
                /* the error of every net: y - squash14(dot), times the learning rate */
                int* at = (int*)(scratch + INDEX);
                Vector128<int> t = Sse41.Max(Sse41.Min(dots, sq), -sq) + Vector128.Create(12 * 16384), f = t & Vector128.Create(127);
                (t >> 7).Store(at);
                /* two neighbours at once, minus 32768 each to fit into signed numbers */
                t = Pick4((byte*)Squash, 2, at, 3) ^ Vector128.Create(unchecked((int)0x80008000u));
                t = (Sse2.MultiplyAddAdjacent(t.AsInt16(), (Vector128.Create(128) - f | f << 16).AsInt16()) + Vector128.Create(32768 * 128)) >> 7;
                t = ((Vector128.Create(y) - t) * lr) >> 10;
                Vector256<int> ea = Avx2.BroadcastScalarToVector256(t), ec = Avx2.BroadcastScalarToVector256(Sse2.Shuffle(t, 2));
                Train8(wa, x10, ea);
                Train8(wa + 8, x20, ea);
                Train8(wc, x10, ec);
                Train8(wc + 8, x20, ec);
                if (TSet.FULL != 0)
                {
                    Vector256<int> eb = Avx2.BroadcastScalarToVector256(Sse2.Shuffle(t, 1));
                    Train8(wa + 16, i2, ea);
                    Train8(wb, x10, eb);
                    Train8(wb + 8, x20, eb);
                    Train8(wb + 16, i2, eb);
                    Train8(wc + 16, i2, ec);
                    if (TSet.FULL == 2)
                    {
                        Train8(wa + 24, i3, ea);
                        Train8(wb + 24, i3, eb);
                        Train8(wc + 24, i3, ec);
                    }
                }
                Learn(scratch, 0, ind, row, s0, count0, some0, ip0, y, TSet.FULL == 0 ? 7 : 8, true);
                if (TSet.FULL != 0) Learn(scratch, 1, ind, row, s1, count1, some1, ip1, y, n1, TSet.FULL == 2 || na == 10);
                int right = mbit == bit ? -1 : 0;
                pm += ((right & 65535) - pm) >> 7 & agrees;
                agrees &= right;
                node = node * 2 + (uint)bit;
                c0 = c0 * 2 + (uint)bit;
            }
            /* the four used slots go back to their buckets */
            uint r4 = (c0 & 15) >> 1 | 8, r3 = r4 >> 1, r2 = r4 >> 2;
            for (int i = 0; i < na; i++) Back(place, rows, i, r2, r3, r4);
            Back(place, rows, Order0Lane<TSet>(), r2, r3, r4);
        }
        *mmp = (ushort)pm;
        return c0 & 255;
    }
}
