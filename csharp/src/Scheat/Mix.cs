// Context mixing: many small models predict each bit, a gated linear network weighs them, an
// arithmetic coder turns the result into output (mix.c, mix_code.inc).
// Follows the ideas of Matt Mahoney's PAQ family.
// Copyright (c) 2026 Taiizor. MIT License.
using System;
using System.Runtime.CompilerServices;
using System.Runtime.Intrinsics;
using System.Runtime.Intrinsics.X86;
using static Scheat.Common;
using static Scheat.Tables;

namespace Scheat;

/// <summary>Context mixing model for text, code, tables, executables and pixels. Parameter of a segment: 0 text,
/// 1 binary, 2..16383 records of that many bytes, Pix.PAR(row, class) for 8-bit pixels, or PAR_X86 and PAR_ARM64 for
/// machine code without its addresses.</summary>
internal sealed unsafe partial class Mix
{
    private const int MIX_CTX = 14, MIX_IN = 32, MATCH_MIN = 6, APM_BINS = 25;

    /* A slot is one uint: bits 0-15 P(1), 16-23 the last 7 bits, 24-31 count.
     * A bucket has 16 of them (64 bytes): a check value, then a binary tree of 4 bits. */
    private const uint SLOT_NEW = 32768 | 1 << 16;
    private const int BUCKET = 64;
    /// <summary>sizeof(Mix) of the C implementation (64-bit): part of the memory figure in the frame header.</summary>
    private const long C_SIZEOF_MIX = 14445920;

    /* places in the core block, in bytes */
    private const int W_C0 = 0;                                     /* int [4][256][MIX_IN]: mixer weights (16 fraction bits), */
    private const int W_C1 = W_C0 + 4 * 4 * 256 * MIX_IN;           /* int [2048][MIX_IN]    selected by different aspects of the context */
    private const int W_COL = W_C1 + 4 * 2048 * MIX_IN;             /* int [2048][MIX_IN] */
    private const int W_PIX = W_COL + 4 * 2048 * MIX_IN;            /* int [2048][MIX_IN] */
    private const int W_STATE = W_PIX + 4 * 2048 * MIX_IN;          /* int [4][256][MIX_IN] */
    private const int W_FINAL = W_STATE + 4 * 4 * 256 * MIX_IN;     /* int [4][1024][4] */
    private const int APM1 = W_FINAL + 4 * 4 * 1024 * 4;            /* int [65536][APM_BINS]: 22-bit probabilities */
    private const int APM2 = APM1 + 4 * 65536 * APM_BINS;           /* int [65536][APM_BINS] */
    private const int ORDER0 = APM2 + 4 * 65536 * APM_BINS;         /* uint [256], or with AVX2 17 buckets */
    private const int SCRATCH = ORDER0 + 17 * BUCKET;               /* see MixAvx2.cs */
    private const int IR = SCRATCH + SCRATCH_SIZE;                        /* Rls [4] */
    private const int IERR = IR + 4 * Rls.SIZE;                     /* ushort [Pix.ERR] */
    private const int IND = IERR + 2 * Pix.ERR;                     /* uint [4][MIX_CTX + 1][256][4]: stretch(p) << 16 | p */
    private const int MM_P = IND + 4 * 4 * (MIX_CTX + 1) * 256 * 4; /* ushort [64] */
    private const int SURE_W = MM_P + 2 * 64;                       /* int [30][4]: see Guess */
    private const int SURE_LENGTH = SURE_W + 4 * 30 * 4;            /* ushort [30][16]: length of the match, the last four guesses */
    private const int SURE_LAST = SURE_LENGTH + 2 * 30 * 16;        /* ushort [65536]: the byte, and what comes before it: one byte, */
    private const int SURE_FOUR = SURE_LAST + 2 * 65536;            /* ushort [65536]: four, */
    private const int SURE_WORD = SURE_FOUR + 2 * 65536;            /* ushort [65536]: the word */
    private const int CORE_SIZE = SURE_WORD + 2 * 65536;
    private const long C_SIZEOF_SURE = 394656;                      /* what skipping adds to the figure above */
    private const int SURE = 65000;                                 /* of 65536: from here on, the one decision is taken, */
    private const int SURE_GATE = 52000;                            /* and below this, not even considered */

    private readonly Block _core, _mm;
    private readonly Block[] _tab;                                  /* one table of buckets per context */
    private readonly uint _tabMask;
    private readonly int _mmShift, _full;
    private long _line, _line2, _mptr;
    private uint _word, _prev, _prev2, _seen;
    private int _mlen;
    private readonly bool _skip;                                    /* bytes that are almost certain are coded with one decision (since 1.5) */
    private uint _mhist;                                            /* the last eight guesses of the match; 0: there is none */

    private static readonly Block Small = SmallTables();
    private static readonly ushort* Rate = (ushort*)Small.P;        /* [256] */
    private static readonly byte* Confidence = Small.P + 512;       /* [256] */
    private static readonly byte* CountClass = Small.P + 768;       /* [256] */

    private static Block SmallTables()
    {
        Block t = new(1024);
        for (int i = 0; i < 256; i++)
        {
            uint r = 655360u / (uint)(10 * i + 16);                 /* 65536 / (n + 1.6) */
            ((ushort*)t.P)[i] = (ushort)(r < 409 ? 409 : r);
            t.P[512 + i] = (byte)(i > 3 ? 4 : i);
            t.P[768 + i] = (byte)(i < 8 ? 0 : i < 16 ? 1 : i < 40 ? 2 : 3);
        }
        return t;
    }

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static uint WithStretch(int p) => (uint)Stretch16(p) << 16 | (uint)p;

    private static int Contexts(int full) => full == 2 ? 14 : full != 0 ? 10 : 6;
    private static long TableBuckets(long bytes, int tabBits)
    {
        long n = 1 << 10;
        while (n < bytes / 2 && n < 1L << tabBits) n *= 2;
        return n;
    }
    private static int MatchBits(long bytes)
    {
        int b = 12;
        while (b < 22 && 1L << b < 2 * bytes) b++;
        return b;
    }
    /// <summary>The figure of the C implementation; this one needs about the same.</summary>
    public static long Memory(long bytes, int full, int tabBits, bool skip) => C_SIZEOF_MIX + (skip ? C_SIZEOF_SURE : 0) + TableBuckets(bytes, tabBits) * BUCKET * Contexts(full) + (4L << MatchBits(bytes));

    /// <summary>bytes: total input the model will see; full: context set, 0 (light), 1 or 2 (maximum);
    /// skip: bytes that are almost certain are coded with one decision.</summary>
    public Mix(long bytes, int full, int tabBits, bool skip)
    {
        long n = TableBuckets(bytes, tabBits);
        _full = full;
        _skip = skip;
        _tabMask = (uint)n - 1;
        _core = new Block(CORE_SIZE);
        _tab = new Block[Contexts(full)];
        for (int i = 0; i < _tab.Length; i++) _tab[i] = new Block(n * BUCKET);
        int mb = MatchBits(bytes);
        _mmShift = 64 - mb;
        _mm = new Block(4L << mb);
        byte* m = _core.P;
        for (int i = 0; i < 17 * 16; i++) ((uint*)(m + ORDER0))[i] = SLOT_NEW;
        uint* ind = (uint*)(m + IND);
        for (int h = 0; h < 256; h++)
        {                             /* start: share of ones in the history */
            int len = 0, ones = 0;
            while (h >> (len + 1) != 0) { ones += h >> len & 1; len++; }
            uint v = WithStretch(65535 * (10 * ones + 4) / (10 * len + 8));
            for (int k = 0; k < 4 * (MIX_CTX + 1); k++) for (int q = 0; q < 4; q++) ind[(k * 256 + h) * 4 + q] = v;
        }
        for (int i = 0; i < 64; i++) ((ushort*)(m + MM_P))[i] = (ushort)(skip && i > 40 ? 50000 : 65535 - 20000 / (i + 1));
        for (int i = 0; i < 30 * 4; i++) ((int*)(m + SURE_W))[i] = 20000;
        for (int i = 0; i < 30 * 16; i++) ((ushort*)(m + SURE_LENGTH))[i] = (ushort)(i < 8 * 16 ? 50000 : 62000);
        new Span<ushort>(m + SURE_LAST, 3 * 65536).Fill(57000);
        int* w = (int*)(m + W_C0);
        int bias = full == 2 ? 31 : full == 0 ? 15 : Avx2.IsSupported ? 23 : 19, start = full == 2 ? 7864 : full != 0 ? 9830 : 13107;
        for (int i = 0; i < W_FINAL / 4; i++) w[i] = i % MIX_IN == bias ? 0 : start;
        w = (int*)(m + W_FINAL);
        for (int i = 0; i < 4 * 1024; i++) for (int j = 0; j < 3; j++) w[i * 4 + j] = full != 0 ? 21845 : 32768;
        int* apm = (int*)(m + APM1);                                /* APM2 follows and starts with the same values */
        for (int j = 0; j < APM_BINS; j++) apm[j] = Squash14((j - 12) * 16384) << 6;
        for (int i = APM_BINS; i < 2 * 65536 * APM_BINS; i++) apm[i] = apm[i - APM_BINS];
        GC.KeepAlive(this);
    }
    /// <summary>A copy of w (mix_clone). Takes over the memory of <paramref name="reuse"/>, a clone of the same
    /// model that is no longer needed, if there is one.</summary>
    public Mix(Mix w, Mix? reuse)
    {
        _full = w._full;
        _skip = w._skip;
        _mhist = w._mhist;
        _tabMask = w._tabMask;
        _mmShift = w._mmShift;
        _core = reuse?._core ?? new Block(w._core.Size, zero: false);
        _mm = reuse?._mm ?? new Block(w._mm.Size, zero: false);
        _tab = reuse?._tab ?? new Block[w._tab.Length];
        _core.CopyFrom(w._core);
        _mm.CopyFrom(w._mm);
        for (int i = 0; i < _tab.Length; i++) (_tab[i] ??= new Block(w._tab[i].Size, zero: false)).CopyFrom(w._tab[i]);
        _line = w._line;
        _line2 = w._line2;
        _mptr = w._mptr;
        _word = w._word;
        _prev = w._prev;
        _prev2 = w._prev2;
        _seen = w._seen;
        _mlen = w._mlen;
    }

    /// <summary>Codes s[a, end). s must hold everything the model has seen before.</summary>
    public void Code(Rc c, byte* s, long a, long end, uint par)
    {
        if (_full == 0) Run<SetLite>(c, s, a, end, par);
        else if (_full == 1) Run<SetFull>(c, s, a, end, par);
        else Run<SetMax>(c, s, a, end, par);
        GC.KeepAlive(this);
    }

    // ---------- context sets ----------
    /* FULL: 0, 1, 2. LANES: mixer inputs: two per context, order 0 (two), match, bias. */
    private interface ISet
    {
        static abstract int FULL { get; }
        static abstract int LANES { get; }
        static abstract int LANE_O0 { get; }
        static abstract int Lane1(int i);
        static abstract int Lane2(int i);
    }
    private readonly struct SetMax : ISet
    {
        public static int FULL => 2;
        public static int LANES => 32;
        public static int LANE_O0 => 28;
        public static int Lane1(int i) => i;
        public static int Lane2(int i) => i + 14;
    }
    private readonly struct SetFull : ISet
    {
        public static int FULL => 1;
        public static int LANES => 24;
        public static int LANE_O0 => 16;
        public static int Lane1(int i) => i < 8 ? i : i + 12;
        public static int Lane2(int i) => i < 8 ? i + 8 : i + 14;
    }
    private readonly struct SetLite : ISet
    {
        public static int FULL => 0;
        public static int LANES => 16;
        public static int LANE_O0 => 12;
        public static int Lane1(int i) => i;
        public static int Lane2(int i) => i + 6;
    }

    // ---------- building blocks ----------
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static void Prefetch(void* p)
    {
        if (Sse.IsSupported) Sse.Prefetch0(p);
    }
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static void PrefetchBucket(uint* t, uint h, uint mask)
    {
        if (!Sse.IsSupported) return;
        uint* pb = t + (nuint)(h * 0x9E3779B1u >> 7 & mask & ~1u) * 16;
        Sse.Prefetch0(pb);
        Sse.Prefetch0(pb + 16);
    }
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static uint* FindBucket(uint* t, uint mask, uint h)
    {
        uint x = h * 0x9E3779B1u >> 7 & mask, chk = (ushort)(h * 0x85EBCA6Bu >> 16 | 1);
        uint* a = t + (nuint)x * 16;
        return *a == chk ? a : FindBucket2(a, t + (nuint)(x ^ 1) * 16, chk);
    }
    [MethodImpl(MethodImplOptions.NoInlining)]
    private static uint* FindBucket2(uint* a, uint* b, uint chk)
    {
        if (*b == chk) return b;
        if (*a != 0 && (*b == 0 || b[1] >> 24 < a[1] >> 24)) a = b;     /* evict the less used one */
        Vector256<uint> v = Vector256.Create(SLOT_NEW);
        v.Store(a);
        v.Store(a + 8);
        *a = chk;
        return a;
    }
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static uint SlotUpdate(uint v, int bit, int y)
    {
        int p = (ushort)v;
        uint n = v >> 24, h = (v >> 16 & 255) * 2 + (uint)bit;
        p += ((y - p) * Rate[n]) >> 16;
        n += n < 255 ? 1u : 0u;
        h = h & 255 | h >> 1 & 128;                                     /* above 255: (h & 127) | 128 */
        return (ushort)p | h << 16 | n << 24;
    }
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static void MapUpdate(uint* q, int y)
    {
        int p = (ushort)*q;
        *q = WithStretch(p + ((y - p) >> 7));
    }
    /* Every product is shifted before it is added: the order of the additions does not matter */
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static int Dot<TSet>(int* w, int* x) where TSet : struct, ISet
    {
        if (Vector256.IsHardwareAccelerated)
        {
            Vector256<int> t = ((Vector256.Load(w) * Vector256.Load(x)) >> 10) + ((Vector256.Load(w + 8) * Vector256.Load(x + 8)) >> 10);
            if (TSet.LANES > 16) t += (Vector256.Load(w + 16) * Vector256.Load(x + 16)) >> 10;
            if (TSet.LANES > 24) t += (Vector256.Load(w + 24) * Vector256.Load(x + 24)) >> 10;
            return Vector256.Sum(t);
        }
        if (Vector128.IsHardwareAccelerated)
        {
            Vector128<int> t = Vector128<int>.Zero;
            for (int i = 0; i < TSet.LANES; i += 4) t += (Vector128.Load(w + i) * Vector128.Load(x + i)) >> 10;
            return Vector128.Sum(t);
        }
        int s = 0;
        for (int i = 0; i < TSet.LANES; i++) s += (w[i] * x[i]) >> 10;
        return s;
    }
    private const int WMAX = 1 << 19;                                   /* 8.0; keeps w * x inside 32 bits */
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static void Train8(int* w, int* x, Vector256<int> e)
    {
        Vector256<int> v = Vector256.Load(w) + ((Vector256.Load(x) * e + Vector256.Create(8192)) >> 14);
        Vector256.Max(Vector256.Min(v, Vector256.Create(WMAX)), Vector256.Create(-WMAX)).Store(w);
    }
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static void Train<TSet>(int* w, int* x, int e) where TSet : struct, ISet
    {
        if (Vector256.IsHardwareAccelerated)
        {
            Vector256<int> ev = Vector256.Create(e);
            Train8(w, x, ev);
            Train8(w + 8, x + 8, ev);
            if (TSet.LANES > 16) Train8(w + 16, x + 16, ev);
            if (TSet.LANES > 24) Train8(w + 24, x + 24, ev);
        }
        else if (Vector128.IsHardwareAccelerated)
        {
            Vector128<int> ev = Vector128.Create(e), r = Vector128.Create(8192), hi = Vector128.Create(WMAX), lo = Vector128.Create(-WMAX);
            for (int i = 0; i < TSet.LANES; i += 4)
            {
                Vector128<int> v = Vector128.Load(w + i) + ((Vector128.Load(x + i) * ev + r) >> 14);
                Vector128.Max(Vector128.Min(v, hi), lo).Store(w + i);
            }
        }
        else
        {
            for (int i = 0; i < TSet.LANES; i++) w[i] = Math.Max(Math.Min(w[i] + ((x[i] * e + 8192) >> 14), WMAX), -WMAX);
        }
    }
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static int ClampW2(long v) => (int)Math.Max(Math.Min(v, 1 << 18), -(1 << 18));

    /// <summary>Adaptive probability map: "when the network says st, what really happens?"</summary>
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static int ApmGet(int* t, int st, out int* slot)
    {
        int x = st + 12 * 16384, j = x >> 14, f = (x & 16383) >> 7;
        slot = t + j + (f >> 6);
        return (t[j] * (128 - f) + t[j + 1] * f) >> 13;
    }
    private static int LogisticArg(int d, int slope) => (int)Math.Max(Math.Min(((long)d * slope) >> 8, SQ_MAX), -SQ_MAX);

    /// <summary>If prediction errors followed a logistic distribution around pd: probability that the next bit is 1,
    /// given that the value lies in [v, v + 2 * half).</summary>
    private static int LogisticBit(int v, int half, int pd32, int slope)
    {
        int a = v != 0 ? Edge(v, pd32, slope) : 0, m = Edge(v + half, pd32, slope), z = v + 2 * half > 255 ? 65536 : Edge(v + 2 * half, pd32, slope);
        uint p = (uint)((long)((z - m) * 2 + 1) * 65535 / ((z - a) * 2 + 3));
        return p > 65535 ? 65535 : (int)p;
    }
    private static int Edge(int x, int pd32, int slope) => Squash14(LogisticArg(x * 32 - 16 - pd32, slope));

    /// <summary>What is known before the bits of a byte are coded.</summary>
    private struct ByteState
    {
        public uint* H;                 /* [16]: hash of every context */
        public uint** Tab;              /* [16] */
        public uint** Cur;              /* [MIX_CTX]: scratch */
        public uint** Ip;               /* [MIX_CTX]: scratch */
        public int* In;                 /* [MIX_IN]: scratch */
        public int Mode, Na, Nord;      /* kind of data, active contexts, plain orders among them (they come first) */
        public uint Col, C1, O3, Expect;
        public uint Near;               /* selects the row of the first probability map */
        public int Ml, Mq, Lr;
        public double Pd;               /* pixels: prediction, */
        public int Pd32, Slope;         /* its fixed point form and certainty */
    }

    // ---------- almost certain bytes ----------
    /// <summary>Is the next byte the one after the last match? Answered before the contexts are looked at, and if the
    /// answer is almost certain, this one decision replaces the eight for the bits.</summary>
    private unsafe struct Guess
    {
        public int P, N;                /* the estimate; the probabilities it is made of: 0 (none), 1 (below the gate) or 4 */
        private int* _w;
        private int _x0, _x1, _x2, _x3;
        private ushort* _q0, _q1, _q2, _q3;

        /// <summary>m: the core block; len, hist: length of the match and the last guesses; ch: the byte that follows it.</summary>
        public void Make(byte* m, int len, uint hist, uint c4, uint word, uint ch)
        {
            int k = len < 16 ? len : len < 32 ? 16 + (len - 16) / 4 : len < 256 ? 20 + len / 32 : len < 1024 ? 28 : 29;
            _q0 = (ushort*)(m + SURE_LENGTH) + k * 16 + (hist & 15);
            P = N = 1;
            if (*_q0 < SURE_GATE) return;
            N = 4;
            _w = (int*)(m + SURE_W) + k * 4;
            uint key = (ch + 256) * 0x2F0B4C47u;
            _q1 = (ushort*)(m + SURE_LAST) + ((c4 & 255) << 8 | ch);
            _q2 = (ushort*)(m + SURE_FOUR) + ((c4 * 0x9E3779B1u ^ key) >> 16);
            _q3 = (ushort*)(m + SURE_WORD) + (((word + (c4 & 255)) * 0x85EBCA6Bu ^ key) >> 16);
            _x0 = Stretch16(*_q0);
            _x1 = Stretch16(*_q1);
            _x2 = Stretch16(*_q2);
            _x3 = Stretch16(*_q3);
            P = Math.Min(Math.Max(Squash14((_x0 * _w[0] + _x1 * _w[1] + _x2 * _w[2] + _x3 * _w[3]) >> 10), 1), 65520);
        }
        public readonly void Learn(bool yes)
        {
            int y = yes ? 65535 : 0;
            *_q0 = (ushort)(*_q0 + ((y - *_q0) >> 6));
            if (N == 1) return;
            int e = ((y - P) * 12) >> 10;
            Weight(ref _w[0], _x0, e);
            Weight(ref _w[1], _x1, e);
            Weight(ref _w[2], _x2, e);
            Weight(ref _w[3], _x3, e);
            *_q1 = (ushort)(*_q1 + ((y - *_q1) >> 5));
            *_q2 = (ushort)(*_q2 + ((y - *_q2) >> 5));
            *_q3 = (ushort)(*_q3 + ((y - *_q3) >> 5));
        }
        private static void Weight(ref int w, int x, int e) => w = Math.Min(Math.Max(w + ((x * e + 8192) >> 14), -(1 << 17)), 1 << 17);
    }

    // ---------- the coding loop ----------
    [SkipLocalsInit]
    private void Run<TSet>(Rc c, byte* s, long a, long end, uint par) where TSet : struct, ISet
    {
        uint row = par & 16383;
        long bpp = par < PAR_CODE ? Pix.BPP[(int)(par >> 14)] : 0;
        int mode = par >= PAR_CODE ? 4 : bpp != 0 ? 3 : par < 2 ? (int)par : 2; /* text, binary, records, pixels, code */
        X86Code? x86 = mode == 4 && (par & 4) == 0 ? new() : null;
        Arm64Code? arm = mode == 4 && (par & 4) != 0 ? new() : null;
        uint** ptr = stackalloc uint*[3 * 16];
        uint* h = stackalloc uint[16];
        long* off = stackalloc long[24];
        byte* inp = stackalloc byte[MIX_IN * 4 + 64];
        ByteState x = default;
        x.H = h;
        x.Tab = ptr;
        x.Cur = ptr + 16;
        x.Ip = ptr + 2 * 16;
        x.In = (int*)(((nuint)inp + 63) & ~(nuint)63);
        x.Mode = mode;
        x.Na = TSet.FULL == 2 ? 14 : TSet.FULL == 0 ? 6 : mode != 0 ? 10 : 9;
        x.Nord = TSet.FULL != 0 ? (mode != 0 || TSet.FULL == 2 ? 6 : 5) : mode == 2 ? 2 : mode == 3 ? 6 : 4;
        for (int i = 0; i < _tab.Length; i++) x.Tab[i] = (uint*)_tab[i].P;
        new Span<uint>(h, 16).Clear();
        LaneState lanes = default;
        if (Avx2.IsSupported) PrepareLanes<TSet>(ref x, out lanes);
        new Span<int>(x.In, MIX_IN).Clear();
        int noff = bpp != 0 ? Pix.Offsets(off, row, bpp) : 0, na = x.Na;
        long lim = a;                                               /* pixels: start of the image */
        ulong c8 = Last8(s, a);
        uint word = _word, prev = _prev, prev2 = _prev2, mask = _tabMask;
        long line = _line, line2 = _line2, mptr = _mptr;
        int mlen = _mlen;
        uint mhist = _mhist;
        bool skip = _skip;
        Guess guess = default;
        uint* mm = (uint*)_mm.P;
        ushort* ierr = (ushort*)(_core.P + IERR);
        Rls* ir = (Rls*)(_core.P + IR);

        for (long pos = a; pos < end; pos++)
        {
            /* ---- contexts for this byte ---- */
            uint c1 = (uint)c8 & 255, mh = (uint)((c8 & 0xffffffffffff) * 0x9E3779B97F4A7C15 >> _mmShift);
            Prefetch(mm + mh);
            if (arm != null && (((uint)pos - par) & 3) == 0) arm.Next((uint)c8);
            uint ch, next = 0;                                      /* next: what follows the match */
            guess.N = 0;
            if (skip && mhist != 0)
            {   /* follow the match, even after a mistake */
                bool ok = s[mptr++] == c1;
                mhist = (mhist * 2 + (ok ? 1u : 0u)) & 255;
                mlen = ok ? Math.Min(mlen + 1, 65535) : 0;
                if (mhist != 0 && mode != 3)
                {
                    next = s[mptr];
                    guess.Make(_core.P, mlen, mhist, (uint)c8, word, next);
                    if (guess.P >= SURE)
                    {
                        bool yes = c.Bit((uint)guess.P, c.Mode != Rc.DEC && s[pos] == next ? 1 : 0) != 0;
                        guess.Learn(yes);
                        guess.N = 0;
                        if (yes)
                        {
                            ch = next;
                            goto Known;
                        }
                    }
                }
            }
            x.Near = c1;
            if (mode == 0) TextContexts<TSet>(h, c8, s, pos, word, prev, prev2, line, line2);
            else if (mode == 1) BinaryContexts<TSet>(h, c8, pos);
            else if (mode == 2) x.Col = RecordContexts<TSet>(h, c8, s, pos, row);
            else if (arm != null) x.Col = arm.Contexts(h, TSet.FULL, (uint)c8, (int)((uint)pos - par) & 3, out x.Near);
            else if (x86 != null) x.Near = x.Col = x86.Contexts(h, TSet.FULL, c8);
            else PixelContexts<TSet>(ref x, s, pos, lim, row, bpp, off, noff);
            for (int i = 0; i < na; i++) PrefetchBucket(x.Tab[i], h[i], mask);

            /* ---- long match: where did the last six bytes occur before? ---- */
            if (skip)
            {
                if (mlen < MATCH_MIN && pos >= MATCH_MIN && mm[mh] != 0)
                {   /* a better one? */
                    long at = mm[mh];
                    int same = 0;
                    while (same < 32 && same < at && s[at - 1 - same] == s[pos - 1 - same]) same++;
                    if (same >= MATCH_MIN) { mptr = at; mlen = same; mhist = 255; }
                }
            }
            else if (mlen > 0 && s[mptr] == c1) { mptr++; if (mlen < 65535) mlen++; }
            else mlen = 0;
            if (pos >= MATCH_MIN)
            {
                if (!skip && mlen == 0 && mm[mh] != 0)
                {
                    mptr = mm[mh];
                    while (mlen < 400 && mlen < mptr && s[mptr - 1 - mlen] == s[pos - 1 - mlen]) mlen++;
                    if (mlen < MATCH_MIN) mlen = 0;
                }
                mm[mh] = (uint)pos;
            }
            bool found = skip ? mhist != 0 : mlen > 0;
            x.Ml = found && mlen == 0 ? 41 + (int)(mhist >> 1 & 1) : mlen < 16 ? mlen : mlen < 32 ? 16 + (mlen - 16) / 4 : mlen < 400 ? 20 + mlen / 32 : 40;
            x.Mq = mlen < 16 ? 1 : mlen < 32 ? 2 : 3;
            x.Expect = found ? s[mptr] | 256u : 0;

            x.Lr = (int)(393 + 5369856 / (4096 + _seen));
            if (_seen < 1u << 30) _seen++;
            x.C1 = c1;
            x.O3 = ((uint)c8 & 0xffffff) * 0x9E3779B1u >> 16;

            int known = c.Mode == Rc.DEC ? 0 : s[pos];
            ch = Avx2.IsSupported ? CodeByteAvx2<TSet>(c, ref x, ref lanes, known) : CodeByte<TSet>(c, ref x, known);

            if (guess.N != 0) guess.Learn(ch == next);

            /* ---- update the history ---- */
        Known:
            if (c.Mode == Rc.DEC) s[pos] = (byte)ch;
            if (mode == 3)
            {
                int d = (int)ch - (int)x.Col;
                ierr[pos & (Pix.ERR - 1)] = (ushort)(d < 0 ? -d : d);
                Rls.Update(ir + (int)(pos % bpp), ch - x.Pd);
            }
            else x86?.Next((uint)c8 >> 8 & 255, c1, ch, (par & 1) != 0);
            c8 = c8 << 8 | ch;
            if (ch >= 'A' && ch <= 'Z') ch += 32;
            if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch >= 128) word = (word + ch + 1) * 0x2C9277B5u;
            else if (word != 0) { prev2 = prev; prev = word; word = 0; }
            if (ch == 10) { line2 = line; line = pos + 1; }
        }
        _word = word;
        _prev = prev;
        _prev2 = prev2;
        _line = line;
        _line2 = line2;
        _mptr = mptr;
        _mlen = mlen;
        _mhist = mhist;
    }

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    internal static uint Order(ulong c8, int n) => (uint)(((n == 8 ? c8 : c8 & ((1ul << (8 * n)) - 1)) + 1) * 0x9E3779B97F4A7C15 >> 32) + (uint)n;

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static void TextContexts<TSet>(uint* h, ulong c8, byte* s, long pos, uint word, uint prev, uint prev2, long line, long line2) where TSet : struct, ISet
    {
        uint c4 = (uint)c8, c1 = c4 & 255, wh = word * 0x2F0B4C47u;
        long lc = pos - line, u = line2 + lc;                       /* same column, previous line */
        uint up = u < line && lc < 4096 ? s[u] : 0u, up1 = u + 1 < line && lc < 4096 ? s[u + 1] : 0u;
        if (lc > 255) lc = 255;
        uint table = (up << 8 | c1) * 0x5BD1E995u + (uint)lc * 0x2C9277B5u + 9;
        if (TSet.FULL == 2)
        {
            h[0] = Order(c8, 1); h[1] = Order(c8, 2); h[2] = Order(c8, 3); h[3] = Order(c8, 4); h[4] = Order(c8, 5); h[5] = Order(c8, 6);
            h[6] = wh + c1 * 0x3D4D51CBu + 77;
            h[7] = wh ^ (prev * 0x5BD1E995u + 991);
            h[8] = wh ^ (prev2 * 0x6F4F2A35u + 1777);
            h[9] = table;
            h[10] = Order(c8, 8);
            h[11] = (wh ^ (prev * 0x5BD1E995u + 313)) + prev2 * 0x2C9277B5u;
            h[12] = (c4 & 0xffff00) * 0x2F0B4C47u + 1;
            h[13] = (up << 16 | up1 << 8 | c1) * 0x3D4D51CBu + (c4 >> 8 & 255) * 0x5BD1E995u + 21;
        }
        else if (TSet.FULL != 0)
        {
            h[0] = Order(c8, 1); h[1] = Order(c8, 2); h[2] = Order(c8, 3); h[3] = Order(c8, 4); h[4] = Order(c8, 6);
            h[5] = wh ^ (prev2 * 0x6F4F2A35u + 1777);
            h[6] = wh + c1 * 0x3D4D51CBu + 77;
            h[7] = wh ^ (prev * 0x5BD1E995u + 991);
            h[8] = table;
        }
        else
        {
            h[0] = Order(c8, 2); h[1] = Order(c8, 3); h[2] = Order(c8, 4); h[3] = Order(c8, 6);
            h[4] = wh ^ (prev * 0x5BD1E995u + 991);
            h[5] = table;
        }
    }
    [MethodImpl(MethodImplOptions.NoInlining)]
    private static void BinaryContexts<TSet>(uint* h, ulong c8, long pos) where TSet : struct, ISet
    {
        uint c4 = (uint)c8, x0 = (c4 & 0xffff00) * 0x2F0B4C47u + 1, x2 = (c4 & 0xf0f0f0f0) * 0x5BD1E995u + 3;
        if (TSet.FULL != 0)
        {
            h[0] = Order(c8, 1); h[1] = Order(c8, 2); h[2] = Order(c8, 3); h[3] = Order(c8, 4); h[4] = Order(c8, 5); h[5] = Order(c8, 6);
            h[6] = x0;
            h[7] = (c4 & 0xff00ff00) * 0x3D4D51CBu + 2;
            h[8] = x2;
            h[9] = (c4 >> 16) * 0x2C9277B5u + 4;
            if (TSet.FULL == 2)
            {
                h[10] = Order(c8, 8);
                h[11] = (c4 & 0xffffff00) * 0x6F4F2A35u + 5;
                h[12] = (uint)(pos & 3) * 0x3D4D51CBu + (c4 & 255) * 0x2F0B4C47u + (c4 >> 24) * 0x5BD1E995u + 6;
                h[13] = (uint)((c8 & 0x00ff00ff00ff00ff) * 0x9E3779B97F4A7C15 >> 32) + 7;
            }
        }
        else
        {
            h[0] = Order(c8, 1); h[1] = Order(c8, 2); h[2] = Order(c8, 3); h[3] = Order(c8, 4);
            h[4] = x0;
            h[5] = x2;
        }
    }
    /// <summary>Returns the column.</summary>
    [MethodImpl(MethodImplOptions.NoInlining)]
    private static uint RecordContexts<TSet>(uint* h, ulong c8, byte* s, long pos, uint row) where TSet : struct, ISet
    {
        uint c4 = (uint)c8, c1 = c4 & 255, up = pos >= row ? s[pos - row] : 0u, up2 = pos >= 2L * row ? s[pos - 2L * row] : 0u;
        uint col = (uint)(pos % row);
        int k = TSet.FULL != 0 ? 6 : 2;
        if (TSet.FULL != 0) { h[0] = Order(c8, 1); h[1] = Order(c8, 2); h[2] = Order(c8, 3); h[3] = Order(c8, 4); h[4] = Order(c8, 5); h[5] = Order(c8, 6); }
        else { h[0] = Order(c8, 2); h[1] = Order(c8, 3); }
        h[k] = (up << 8 | c1) * 0x2F0B4C47u + 5;
        h[k + 1] = (up << 8 | up2) * 0x3D4D51CBu + 6;
        h[k + 2] = (col << 8 | c1) * 0x5BD1E995u + 7;
        h[k + 3] = (col << 8 | up) * 0x2C9277B5u + 8;
        if (TSet.FULL == 2)
        {
            uint upl = pos > row ? s[pos - row - 1] : 0u, upr = row > 1 && pos >= row ? s[pos - row + 1] : 0u;
            h[10] = (up << 16 | upl << 8 | c1) * 0x6F4F2A35u + 12;
            h[11] = (col << 16 | up << 8 | up2) * 0x9E3779B1u + 13;
            h[12] = (up << 16 | upr << 8 | c1) * 0x2545F491u + 14;
            h[13] = (col << 8 | (c4 >> 8 & 255)) * 0x85EBCA6Bu + 15;
        }
        return col;
    }
    [MethodImpl(MethodImplOptions.NoInlining)]
    private void PixelContexts<TSet>(ref ByteState x, byte* s, long pos, long lim, uint row, long bpp, long* off, int noff) where TSet : struct, ISet
    {
        uint* h = x.H;
        ushort* ierr = (ushort*)(_core.P + IERR);
        uint ch = (uint)(pos % bpp);
        double pd = Pix.Predict((Rls*)(_core.P + IR) + ch, s, pos, lim, off, noff);
        x.Pd = pd;
        x.Pd32 = (int)(pd * 32 + 0.5);
        uint PX(long o) => pos >= lim + o ? s[pos - o] : 0u;
        uint w = PX(bpp), n = PX(row), nw = PX(row + bpp), ne = PX(row - bpp), p1 = PX(1), p2 = PX(2), pr = (uint)(pd + 0.5);
        int gr = (int)(w + n) - (int)nw;
        gr = gr < 0 ? 0 : gr > 255 ? 255 : gr;
        int ea = pos >= lim + row + bpp ? Pix.Energy(ierr, pos, row, bpp) : 64;
        x.Slope = 13107200 / (8 * ea + 30);
        uint eq = ea < 4 ? 0u : ea < 10 ? 1u : ea < 20 ? 2u : ea < 36 ? 3u : ea < 60 ? 4u : ea < 100 ? 5u : ea < 180 ? 6u : 7u;
        uint e1 = (uint)ierr[(pos - 1) & (Pix.ERR - 1)] >> 2;
        if (e1 > 31) e1 = 31;
        uint v1 = pr << 3 | eq, v3 = w << 16 | n << 8 | nw, v5 = p1 << 16 | p2 << 8 | n, v6 = pr << 8 | e1 << 3 | eq >> 1, v7 = (uint)gr << 3 | eq, v8 = n << 8 | ne;
        if (TSet.FULL != 0)
        {
            h[0] = pr; h[1] = v1; h[2] = w << 8 | n; h[3] = v3; h[4] = (w << 24 | n << 16 | nw << 8 | ne) * 0x2F0B4C47u;
            h[5] = v5; h[6] = v6; h[7] = v7; h[8] = v8; h[9] = p1 << 8 | w;
            if (TSet.FULL == 2)
            {
                uint nn = PX(2L * row), ww = PX(2 * bpp);
                h[10] = (pr << 8 | w) + (1u << 24); h[11] = (pr << 8 | n) + (2u << 24);
                h[12] = (n << 16 | nn << 8 | ne) + (3u << 24); h[13] = (w << 16 | ww << 8 | (uint)gr) + (4u << 24);
            }
        }
        else { h[0] = v1; h[1] = v3; h[2] = v5; h[3] = v6; h[4] = v7; h[5] = v8; }
        for (int i = 0; i < x.Na; i++) h[i] = (h[i] ^ ch << 28) * 0x9E3779B1u + (uint)i * 0x5BD1E995u + 11;
        x.Col = pr;
    }

    /// <summary>Codes the eight bits of a byte, high first. All indices below are bounded by construction: c0 is
    /// 1..255, b 0..7, C1 and (for pixels) Col at most 255; history and count are single bytes.</summary>
    [SkipLocalsInit]
    [MethodImpl(MethodImplOptions.NoInlining)]
    private uint CodeByte<TSet>(Rc c, ref ByteState x, int byt) where TSet : struct, ISet
    {
        byte* m = _core.P;
        uint* h = x.H;
        uint** tab = x.Tab, cur = x.Cur;
        uint** ip = x.Ip;
        int* inp = x.In;
        int mode = x.Mode, na = x.Na, nord = x.Nord, lr = x.Lr;
        int set = Math.Min(mode, 3);                                /* code borrows the weights for pixels */
        uint mask = _tabMask, expect = x.Expect;
        uint* ind = (uint*)(m + IND) + set * (MIX_CTX + 1) * 256 * 4;
        int* wbs = null;
        if (TSet.FULL != 0) wbs = mode >= 3 ? (int*)(m + W_PIX) + x.Col * 8 * MIX_IN : mode == 2 ? (int*)(m + W_COL) + (x.Col & 255) * 8 * MIX_IN : (int*)(m + W_C1) + x.C1 * 8 * MIX_IN;
        int* rows1 = (int*)(m + APM1) + ((mode == 3 ? x.Col : x.Near) << 8) * APM_BINS;
        ushort* mmp = (ushort*)(m + MM_P) + x.Ml;
        uint c0 = 1;

        for (int b = 7; b >= 0; b--)
        {
            int* row1 = rows1 + c0 * APM_BINS, row2 = null;
            Prefetch(row1 + 4);
            Prefetch(row1 + 20);
            if (TSet.FULL != 0)
            {
                row2 = (int*)(m + APM2) + ((x.O3 ^ (c0 * 0x9D5u)) & 0xffff) * APM_BINS;
                Prefetch(row2 + 4);
                Prefetch(row2 + 20);
            }
            if (b == 7 || b == 3)
            {
                if (b == 3)
                {
                    for (int i = 0; i < na; i++)
                    {
                        h[i] += c0 * 0x6F4F2A35u;
                        PrefetchBucket(tab[i], h[i], mask);
                    }
                }
                for (int i = 0; i < na; i++) cur[i] = FindBucket(tab[i], mask, h[i]);
            }
            int node = b >= 4 ? (int)c0 : (int)((1u << (3 - b)) | (c0 & ((1u << (3 - b)) - 1))); /* 1..15; 0 is the check value */

            /* 1. every context predicts */
            int seen = 0;
            for (int i = 0; i < na; i++)
            {
                uint q = cur[i][node], n = q >> 24;
                uint* p2 = ind + ((((i << 8) | (int)(q >> 16 & 255)) << 2) | CountClass[n]);
                ip[i] = p2;
                inp[TSet.Lane1(i)] = (Stretch16((ushort)q) * Confidence[n]) >> 2;
                inp[TSet.Lane2(i)] = n != 0 ? (int)*p2 >> 16 : 0;
                if (i < nord && n != 0) seen = i + 1;
            }
            int mbit = expect != 0 && expect >> (b + 1) == c0 ? (int)(expect >> b) & 1 : -1;
            int ms = mbit < 0 ? 0 : x.Mq;
            uint* q0 = (uint*)(m + ORDER0) + c0;
            uint n0 = *q0 >> 24;
            uint* ip0 = ind + ((((MIX_CTX << 8) | (int)(*q0 >> 16 & 255)) << 2) | CountClass[n0]);
            if (mode == 3)
            {
                int v = (int)(c0 << (b + 1) & 255);
                inp[TSet.LANE_O0] = Stretch16(LogisticBit(v, 1 << b, x.Pd32, x.Slope));
                inp[TSet.LANE_O0 + 1] = Stretch16(LogisticBit(v, 1 << b, x.Pd32, x.Slope * 2 / 5));
            }
            else
            {
                inp[TSet.LANE_O0] = (Stretch16((ushort)*q0) * Confidence[n0]) >> 2;
                inp[TSet.LANE_O0 + 1] = n0 != 0 ? (int)*ip0 >> 16 : 0;
            }
            inp[TSet.LANE_O0 + 2] = mbit < 0 ? 0 : mbit != 0 ? Stretch16(*mmp) : -Stretch16(*mmp);
            inp[TSet.LANE_O0 + 3] = 77;

            /* 2. a small gated network combines them */
            int* wa = (int*)(m + W_C0) + ((uint)set << 8 | c0) * MIX_IN, wc = (int*)(m + W_STATE) + (set * 256 + seen * 32 + ms * 8 + b) * MIX_IN;
            int* w2 = (int*)(m + W_FINAL) + (((uint)set * 4 + (uint)ms) * 256 + c0) * 4, wb = null;
            int da = Dot<TSet>(wa, inp), dc = Dot<TSet>(wc, inp), db = 0;
            long st64 = (long)da * w2[0] + (long)dc * w2[2];
            if (TSet.FULL != 0)
            {
                wb = wbs + b * MIX_IN;
                db = Dot<TSet>(wb, inp);
                st64 += (long)db * w2[1];
            }
            int st = (int)Math.Max(Math.Min(st64 >> 16, SQ_MAX), -SQ_MAX);
            int p0 = Squash14(st), q1 = ApmGet(row1, st, out int* a1), p;
            int* a2 = null;
            if (TSet.FULL != 0) p = (2 * p0 + 3 * q1 + 3 * ApmGet(row2, st, out a2)) >> 3;
            else p = (p0 + q1) >> 1;
            p = Math.Min(Math.Max(p, 1), 65535);

            /* 3. code the bit */
            int bit = c.Bit((uint)p, byt >> b & 1);

            /* 4. learn from it */
            int y = -bit & 65535;
            long e2 = y - p0;
            w2[0] = ClampW2(w2[0] + ((e2 * da) >> 23));
            w2[2] = ClampW2(w2[2] + ((e2 * dc) >> 23));
            Train<TSet>(wa, inp, ((y - Squash14(da)) * lr) >> 10);
            Train<TSet>(wc, inp, ((y - Squash14(dc)) * lr) >> 10);
            *a1 += ((bit << 22) - *a1) >> 6;
            if (TSet.FULL != 0)
            {
                w2[1] = ClampW2(w2[1] + ((e2 * db) >> 23));
                Train<TSet>(wb, inp, ((y - Squash14(db)) * lr) >> 10);
                *a2 += ((bit << 22) - *a2) >> 6;
            }
            for (int i = 0; i < na; i++)
            {
                uint* sl = cur[i] + node;
                uint q = *sl;
                if (q >> 24 != 0) MapUpdate(ip[i], y);
                *sl = SlotUpdate(q, bit, y);
            }
            if (n0 != 0) MapUpdate(ip0, y);
            *q0 = SlotUpdate(*q0, bit, y);
            if (mbit >= 0) *mmp = (ushort)(*mmp + (((mbit == bit ? 65535 : 0) - *mmp) >> 7));
            c0 = c0 * 2 + (uint)bit;
        }
        return c0 & 255;
    }
}
