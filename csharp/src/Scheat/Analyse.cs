// Per-segment analysis: text, records, pixels, sound or incompressible? Encoder only (analyse.c).
// Copyright (c) 2026 Taiizor. MIT License.
using System;
using System.Numerics;
using System.Runtime.CompilerServices;
using static Scheat.Common;
using static Scheat.Tables;

namespace Scheat;

/// <summary>Decides how each 32 KB segment is modelled.</summary>
internal sealed unsafe class Analysis(byte[] s, int n, Hints hints, bool mixing, bool signals)
{
    private const int CHUNK = 32;                       /* segments analysed by one job */
    private const int LT_BITS = 18;
    private const int RECORD_MAX = 1024;
    private const ulong COST_MAX = ~0ul >> 8;

    /// <summary>Results, one per segment.</summary>
    public readonly byte[] Kind = new byte[(n + (long)SEG - 1) / SEG];
    public readonly uint[] Par = new uint[(n + (long)SEG - 1) / SEG];
    private readonly bool _mixing = mixing;             /* the general coder is the context mixer (levels 6-9) */
    private readonly bool _signals = signals;           /* look for unannounced audio and images */

    /// <summary>log2(v) with 16 fraction bits, interpolated linearly.</summary>
    private static uint Lg(ulong v)
    {
        int n = BitOperations.Log2(v);
        return (uint)n * 65536 + (uint)(n > 16 ? v >> (n - 16) : v << (16 - n)) - 65536;
    }
    /// <summary>Cost of the segment with a plain order-0 model.</summary>
    private static ulong Order0Cost(byte* s, int n)
    {
        uint* c = stackalloc uint[256];
        new Span<uint>(c, 256).Clear();
        ulong t = 0;
        for (int i = 0; i < n; i++) c[s[i]]++;
        for (int i = 0; i < 256; i++) if (c[i] != 0) t += (ulong)c[i] * (Lg((ulong)n) - Lg(c[i]));
        return t;
    }

    /// <summary>A miniature of the mixing model: orders 1-3.</summary>
    private sealed class Light
    {
        private readonly Block _mem = new(3 * (1 << LT_BITS) * sizeof(ushort), zero: false);
        private int _w0 = 26214, _w1 = 26214, _w2 = 26214;
        private readonly uint[] _each = new uint[SEG];  /* the cost of every byte in the last segment */

        public Light() => new Span<ushort>(_mem.P, 3 << LT_BITS).Fill(32768);

        public ulong Cost(byte* s, long a, long end)
        {
            const uint MASK = (1u << LT_BITS) - 1;
            ushort* t0 = (ushort*)_mem.P, t1 = t0 + (1 << LT_BITS), t2 = t1 + (1 << LT_BITS);
            ulong cost = 0;
            int w0 = _w0, w1 = _w1, w2 = _w2;
            for (long pos = a; pos < end; pos++)
            {
                ulong before = cost;
                uint c = (uint)Last8(s, pos), c0 = 1, byt = s[pos];
                uint h0 = (c & 255) << 8, h1 = (c & 0xffff) * 0x9E3779B1u >> (32 - LT_BITS), h2 = ((c & 0xffffff) + 1) * 0x85EBCA6Bu >> (32 - LT_BITS);
                for (int b = 7; b >= 0; b--)
                {
                    int bit = (int)(byt >> b & 1);
                    ushort* q0 = t0 + (h0 | c0), q1 = t1 + ((h1 ^ c0 * 0x9E35u) & MASK), q2 = t2 + ((h2 ^ c0 * 0x9E35u) & MASK);
                    int x0 = Stretch16(*q0), x1 = Stretch16(*q1), x2 = Stretch16(*q2);
                    int p = Squash14((w0 * x0 >> 10) + (w1 * x1 >> 10) + (w2 * x2 >> 10)), y = -bit & 65535;
                    cost += Rc.CostOf((uint)Math.Max(p, 1), bit);
                    int e = (y - p) * 197 >> 10;
                    w0 += (x0 * e + 8192) >> 14;
                    w1 += (x1 * e + 8192) >> 14;
                    w2 += (x2 * e + 8192) >> 14;
                    *q0 = (ushort)(*q0 + ((y - *q0) >> 4));
                    *q1 = (ushort)(*q1 + ((y - *q1) >> 4));
                    *q2 = (ushort)(*q2 + ((y - *q2) >> 4));
                    c0 = c0 * 2 + (uint)bit;
                }
                _each[pos - a] = (uint)(cost - before);
            }
            _w0 = w0; _w1 = w1; _w2 = w2;
            GC.KeepAlive(this);
            return cost;
        }
        /// <summary>The part of that cost that a dictionary saves: what repeats something not far back. Tables do that, signals
        /// never.</summary>
        public ulong Repeated(byte* s, long a, long end)
        {
            const int WINDOW = 1 << 18, LEN = 16;
            const ulong TOKEN = 24 << 16;
            long from = Math.Max(a - WINDOW, 0), done = a;
            uint[] last = new uint[1 << 16];
            ulong sum = 0;
            for (long i = from; i + LEN <= end; i++)
            {
                ReadOnlySpan<byte> p = new(s + i, LEN);
                uint h = Le32(p, 0) * 0x9E3779B1u ^ Le32(p, 4) * 0x85EBCA6Bu ^ Le32(p, 8) * 0xC2B2AE35u ^ Le32(p, 12) * 0x27D4EB2Fu;
                ref uint q = ref last[h >> 16];
                if (i >= a && q != 0 && p.SequenceEqual(new ReadOnlySpan<byte>(s + from + q - 1, LEN)))
                {
                    ulong t = 0;
                    for (long k = Math.Max(i, done); k < i + LEN; k++) t += _each[k - a];
                    if (i > done || done == a) t -= Math.Min(t, TOKEN);
                    sum += t;
                    done = i + LEN;
                }
                q = (uint)(i - from) + 1;
            }
            return sum;
        }
    }

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static int Sample(byte* p) => (short)(p[0] | p[1] << 8);

    /// <summary>16-bit samples: roughly how many bits do the differences between neighbours need?</summary>
    private static ulong DiffCost(byte* s, long a, long end, int step)
    {
        ulong sum = 0, n = 0;
        for (long p = a + step; p + 1 < end; p += 2, n++)
        {
            int d = Sample(s + p) - Sample(s + p - step);
            sum += (uint)(d < 0 ? -d : d);
        }
        return n != 0 ? (ulong)(Lg(sum * 256 / n + 128) - 6 * 65536) * n : COST_MAX;
    }
    /// <summary>16-bit images: how many samples back does the data resemble itself most?</summary>
    private static uint RowWidth(short[] x, byte* s, long a, long end, uint prev)
    {
        const int N = 4096, WMAX = (int)Sig.WMAX;
        long t0 = a >= 2 * WMAX ? a : a + 2 * WMAX;
        if (t0 + 2 * N > end) return 0;
        for (int i = 0; i < N + WMAX; i++) x[i] = (short)Sample(s + t0 - 2 * WMAX + 2 * i);
        ulong sum = 0;
        uint best = ~0u, dp = ~0u, w = 0;
        ReadOnlySpan<short> p = x.AsSpan(WMAX, N);
        for (int k = 32; k <= WMAX; k++)
        {
            uint d = Distance(p, x.AsSpan(WMAX - k, N));
            sum += d;
            if (k == prev) dp = d;
            if (d < best) { best = d; w = (uint)k; }
        }
        if ((ulong)best * 10 > sum / (WMAX - 31) * 7) return 0;
        return prev != 0 && dp <= best + best / 5 ? prev : w; /* change the width only for a reason */
    }
    /// <summary>Sum of the absolute differences. The order of the additions does not matter.</summary>
    private static uint Distance(ReadOnlySpan<short> p, ReadOnlySpan<short> q)
    {
        uint d = 0;
        int i = 0;
        if (Vector.IsHardwareAccelerated)
        {
            Vector<uint> t = Vector<uint>.Zero;
            for (; i <= p.Length - Vector<short>.Count; i += Vector<short>.Count)
            {
                Vector<short> a = new(p[i..]), b = new(q[i..]);
                Vector.Widen(Vector.AsVectorUInt16(Vector.Max(a, b) - Vector.Min(a, b)), out Vector<uint> lo, out Vector<uint> hi);
                t += lo + hi;
            }
            d = Vector.Sum(t);
        }
        for (; i < p.Length; i++) { int v = p[i] - q[i]; d += (uint)(v < 0 ? -v : v); }
        return d;
    }
    /// <summary>Text (0), binary (1), or records: at which distance do bytes repeat most often?</summary>
    private static uint Layout(uint[] cnt, byte* s, long a, long end)
    {
        long n = end - a, txt = 0;
        for (long p = a; p < end; p++) if ((s[p] >= 32 && s[p] < 127) || s[p] == 10 || s[p] == 13 || s[p] == 9 || s[p] >= 0xC2) txt++;
        if (txt * 100 >= n * 90) return 0;
        if (n < 4 * RECORD_MAX) return 1;
        uint best = 0;
        int rb = 0;
        ulong sum = 0;
        for (int r = 3; r <= RECORD_MAX; r++)
        {
            uint c = CountEqual(s + a + RECORD_MAX, s + a + RECORD_MAX - r, (int)n - RECORD_MAX);
            cnt[r] = c;
            sum += c;
            if (c > best) { best = c; rb = r; }
        }
        ulong avg = sum / (RECORD_MAX - 2);
        if ((ulong)best * 2 < avg * 5 || (ulong)best * 20 < avg * 20 + (ulong)n) return 1;
        for (int r = 3; r < rb; r++)                    /* the record itself, not a multiple */
            if (rb % r == 0 && (ulong)cnt[r] * 5 > avg + 4 * (ulong)best) return (uint)r;
        return (uint)rb;
    }
    private static uint CountEqual(byte* p, byte* q, int m)
    {
        uint c = 0;
        int i = 0, V = Vector<byte>.Count;
        while (Vector.IsHardwareAccelerated && m - i >= V)
        {
            Vector<byte> t = Vector<byte>.Zero;         /* no counter can overflow in 255 rounds */
            for (int k = 0; k < 255 && m - i >= V; k++, i += V) t -= Vector.Equals(Vector.Load(p + i), Vector.Load(q + i));
            Vector.Widen(t, out Vector<ushort> lo, out Vector<ushort> hi);
            Vector.Widen(lo + hi, out Vector<uint> a, out Vector<uint> b);
            c += Vector.Sum(a + b);
        }
        for (; i < m; i++) if (p[i] == q[i]) c++;
        return c;
    }

    private static ulong DryCost(Sig g, byte* s, long a, long end, int kind, uint par, bool cont)
    {
        Rc c = Rc.StartDry();
        g.Code(c, s, a, end, kind, par, cont);
        return c.Cost;
    }

    private void Chunk(int j)
    {
        int i0 = j * CHUNK, i1 = Math.Min(i0 + CHUNK, Kind.Length);
        short[] zx = new short[4096 + Sig.WMAX];
        uint[] zcnt = new uint[RECORD_MAX + 1];
        Light? l = null;
        Sig?[] g = new Sig?[3];                         /* mono, stereo, image */
        uint W = 0;
        fixed (byte* p = s)
        {                           /* only read: the coder runs dry */
            for (int i = i0; i < i1; i++)
            {
                long a = (long)i * SEG, end = Math.Min(a + SEG, n);
                ulong raw = (ulong)(end - a) << 19;
                int kind = SEG_GEN;
                uint par = 0;
                bool hinted = hints.At(a, end, out Hint H);
                ulong h0 = Order0Cost(p + a, (int)(end - a));
                if (hinted && H.Kind is SEG_GEN or SEG_PIX8)
                {
                    Kind[i] = _mixing ? (byte)SEG_GEN : H.Kind;
                    Par[i] = _mixing || H.Kind == SEG_PIX8 ? H.Par : 0;
                    continue;
                }
                ulong d0 = DiffCost(p, a, end, 2), d1 = DiffCost(p, a + 1, end, 2), d2 = DiffCost(p, a, end, 4);
                ulong dmin = Math.Min(Math.Min(d0, d1), d2);
                bool sound = hinted || (_signals && dmin < h0 - h0 / 16), noise = h0 > raw - raw / 64;
                if (sound || noise)
                {
                    if (l == null)
                    {
                        l = new Light();
                        if (i != 0) l.Cost(p, a - SEG, a); /* warm up on the previous segment */
                    }
                    ulong L = l.Cost(p, a, end), best = COST_MAX;
                    if (sound)
                    {
                        for (int k = 0; k < 3; k++) g[k] ??= new Sig();
                        if (hinted)
                        {
                            uint frame = ((H.Par & Sig.S24) != 0 ? 3u : 2u) * (H.Kind == SEG_STEREO ? 2u : 1u);
                            uint ph = (uint)((H.A > a ? H.A - a : frame - (a - H.A) % frame) % frame);
                            kind = H.Kind;
                            par = (H.Par & (Sig.PHASE(1) - 1)) | Sig.PHASE(ph);
                            best = DryCost(g[0]!, p, a, end, kind, par, false);
                        }
                        else
                        {
                            uint ph = d1 < d0 && d1 < d2 ? Sig.PHASE(1) : 0;
                            ulong mono = DryCost(g[0]!, p, a, end, SEG_MONO, ph, false), st = DryCost(g[1]!, p, a, end, SEG_STEREO, ph, false);
                            uint w = ph != 0 ? 0 : RowWidth(zx, p, a, end, W);
                            ulong img = COST_MAX;
                            if (w != 0) img = DryCost(g[2]!, p, a, end, SEG_MONO, w, i > i0 && w == W);
                            best = mono;
                            kind = SEG_MONO;
                            par = ph;
                            if (img < best - best / 200) { best = img; par = w; W = w; }
                            if (st < best - best / 200) { best = st; kind = SEG_STEREO; par = ph; }
                        }
                    }
                    if (sound && !hinted && best < L - L / 32)
                    {
                        ulong t = l.Repeated(p, a, end);
                        if (t > raw / 8) L -= t;            /* less: the plain background of a picture */
                    }
                    if (!(best < L - L / 32 && best < raw - raw / 100))
                    {
                        par = 0;
                        kind = L > raw - raw / 500 ? SEG_RAW : SEG_GEN;
                    }
                }
                Kind[i] = (byte)kind;
                Par[i] = kind != SEG_GEN ? par : _mixing ? Layout(zcnt, p, a, end) : 0;
            }
        }
    }

    public void Run(Env e)
    {
        Pool.Parallel(e, (Kind.Length + CHUNK - 1) / CHUNK, Chunk);
        if (!_mixing) return;
        /* a record length is only credible if most neighbouring segments agree */
        uint[] p = (uint[])Par.Clone();
        for (int i = 0; i < p.Length; i++)
        {
            if (Kind[i] != SEG_GEN || p[i] < 2 || p[i] > RECORD_MAX || hints.At((long)i * SEG, Math.Min((i + 1L) * SEG, n), out _)) continue;
            int same = 0, all = 0;
            for (int k = Math.Max(i - 4, 0); k <= i + 4 && k < p.Length; k++)
                if (Kind[k] == SEG_GEN && p[k] != 0 && p[k] < PAR_CODE) { all++; if (p[k] == p[i]) same++; }
            if (same * 2 <= all) Par[i] = 1;
        }
    }

    // ---------- sorted text ----------
    private const int TEXT_MIN = 64;                    /* segments: with less, the mixer needs less space */
    private const int TRIAL = 8;                        /* segments */
    /// <summary>A megabyte: its size when sorted, compared with level 1 (percent); who is tested instead, or -1.</summary>
    private struct Trial
    {
        public int Sorted, Ratio, Like;
        public bool Yes;
    }

    /// <summary>Sorting codes prose and databases ten times as fast as the mixer, and as well if there is enough of them;
    /// program sources, tables and markup need up to a third more space with it. So each megabyte is first compared with what
    /// the fastest level makes of it, which rules out programs. Then a piece is coded with both; similar neighbours share the
    /// answer. full, tabBits: the model they are compared with.</summary>
    public void FindText(Env e, int full, int tabBits)
    {
        System.Collections.Generic.List<int> list = [];
        for (int i = 0; i < Kind.Length; i++) if (Kind[i] == SEG_GEN && Par[i] <= RECORD_MAX) list.Add(i);
        int cnt = list.Count, chunks = (cnt + CHUNK - 1) / CHUNK;
        if (cnt < TEXT_MIN) return;
        Trial[] trial = new Trial[chunks];
        Pool.Parallel(e, chunks, j =>
        {
            if (cnt - j * CHUNK < TRIAL) return;        /* the rest at the end */
            byte[] t = Middle(j, TRIAL / 2, out _);
            ref Trial r = ref trial[j];
            r.Sorted = SortedSize(t);
            Rc c = Rc.StartEnc();
            fixed (byte* p = t) Lz.Encode(c, p, t.Length, 1);
            c.Finish();
            r.Ratio = (int)(r.Sorted * 100L / (c.Out.N + 1));
        });
        int last = -1;
        for (int j = 0; j < chunks; j++)
        {
            ref Trial r = ref trial[j];
            r.Like = -1;
            if (cnt - j * CHUNK < TRIAL) { if (j != 0) r.Like = trial[j - 1].Like; break; }
            if (r.Ratio > 92) continue;
            bool near = last >= 0 && r.Ratio <= trial[last].Ratio + 5 && trial[last].Ratio <= r.Ratio + 5
                && r.Sorted <= trial[last].Sorted / 4 * 5 && trial[last].Sorted <= r.Sorted / 4 * 5;
            if (!near) last = j;
            r.Like = last;
        }
        Pool.Parallel(e, chunks, j =>
        {
            if (trial[j].Like != j) return;
            byte[] t = Middle(j, TRIAL, out int first);
            long sorted = SortedSize(t);
            Mix m = new(t.Length, full, tabBits, true);
            Rc c = Rc.StartEnc();
            fixed (byte* p = t) for (int k = 0; k < TRIAL; k++) m.Code(c, p, k * SEG, Math.Min((k + 1) * SEG, t.Length), Par[list[first + k]]);
            c.Finish();
            trial[j].Yes = sorted * 100 <= c.Out.N * 110L;
        });
        int found = 0;
        for (int i = 0; i < cnt; i++) if (IsText(i)) found++;
        if (found < TEXT_MIN) return;
        for (int i = 0; i < cnt; i++) if (IsText(i)) { Kind[list[i]] = SEG_TEXT; Par[list[i]] = 0; }

        bool IsText(int i) => trial[i / CHUNK].Like is >= 0 and int l && trial[l].Yes;
        /* segments in the middle of a chunk, and the number of the first */
        byte[] Middle(int j, int count, out int first)
        {
            first = j * CHUNK + (Math.Min(CHUNK, cnt - j * CHUNK) - count) / 2;
            Buf t = new();
            for (int k = first; k < first + count; k++) t.Put(s.AsSpan(list[k] * (int)SEG, (int)Math.Min(SEG, n - list[k] * SEG)));
            return t.Span.ToArray();
        }
        static int SortedSize(byte[] t)
        {
            byte[] sorted = Bwt.Sort(t, t.Length, new uint[Bwt.ROWS]);
            Rc c = Rc.StartEnc();
            fixed (byte* p = sorted) Bwt.Code(c, p, sorted.Length);
            c.Finish();
            return c.Out.N;
        }
    }
}
