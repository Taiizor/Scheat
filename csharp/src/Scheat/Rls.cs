// Recursive least squares: a linear predictor that keeps re-fitting itself (rls.h).
// This is the only floating point code in Scheat besides the numeric tables. Only + - * / and
// comparisons on binary64 are used. The vectors here compute every element with exactly the
// operations of the C code, in the same order; sums over a vector are always scalar. Never
// use fused multiply-add: the smallest difference makes the decoder lose track.
// Copyright (c) 2026 Taiizor. MIT License.
using System;
using System.Numerics;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;

namespace Scheat;

/// <summary>Lives in memory that does not move; always used through a pointer.</summary>
[StructLayout(LayoutKind.Explicit, Size = SIZE)]
internal unsafe struct Rls
{
    public const int MAX = 32;
    public const int SIZE = 64 + 8 * (MAX + MAX + MAX * MAX);
    private const double LAMBDA = 0.998, INV_LAMBDA = 1.002004008016032; /* the double nearest to 1 / 0.998 */

    [FieldOffset(0)] public int N;
    [FieldOffset(64)] public fixed double W[MAX];
    [FieldOffset(64 + 8 * MAX)] public fixed double H[MAX];
    [FieldOffset(64 + 16 * MAX)] public fixed double P[MAX * MAX];

    private static readonly double[] Iota = MakeIota();
    private static double[] MakeIota()
    {
        double[] a = new double[MAX];
        for (int i = 0; i < MAX; i++) a[i] = i;
        return a;
    }

    public static void Init(Rls* r, int n)
    {
        r->N = n;
        for (int i = 0; i < MAX; i++)
        {
            r->W[i] = 0;
            for (int j = 0; j < MAX; j++) r->P[i * MAX + j] = i == j ? 1 : 0;
        }
        r->W[0] = 1;
    }
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    public static double Predict(Rls* r)
    {
        double s = 0;
        double* w = r->W, h = r->H;
        for (int i = 0, n = r->N; i < n; i++) s += w[i] * h[i];
        return s;
    }

    public static void Update(Rls* r, double err)
    {
        if (Vector.IsHardwareAccelerated && 4 * Vector<double>.Count <= MAX) UpdateVector(r, err);
        else UpdateScalar(r, err);
    }
    /// <summary>The C code, line by line.</summary>
    internal static void UpdateScalar(Rls* r, double err)
    {
        double* g = stackalloc double[MAX], w = r->W, h = r->H, p = r->P;
        double d = LAMBDA, tr = 0;
        int n = r->N;
        for (int i = 0; i < n; i++) g[i] = 0;
        for (int j = 0; j < n; j++)
        {
            double hj = h[j];
            double* pj = p + j * MAX;
            for (int i = 0; i < n; i++) g[i] += pj[i] * hj;
        }
        for (int i = 0; i < n; i++) d += h[i] * g[i];
        for (int i = 0; i < n; i++) w[i] += g[i] * err / d;
        for (int i = 0; i < n; i++)
        {
            double k = g[i] / d;
            double* pi = p + i * MAX;
            for (int j = 0; j < n; j++) pi[j] = (pi[j] - k * g[j]) * INV_LAMBDA;
        }
        for (int i = 0; i < n; i++)
        { /* keep the matrix exactly symmetric */
            for (int j = 0; j < i; j++) p[j * MAX + i] = p[i * MAX + j];
            tr += p[i * MAX + i];
        }
        if (Degenerate(tr, w[0])) Init(r, n);
    }
    /* start over if it degenerates; the decoder does so at the same moment */
    private static bool Degenerate(double tr, double w0) => !(tr > 0 && tr < 1e9) || !(w0 > -1e6 && w0 < 1e6);

    /// <summary>The same results, bit for bit. Vectors may cover elements beyond n (all arrays have MAX of
    /// them); those of g and P are zero there and nobody reads the others.</summary>
    [SkipLocalsInit]
    internal static void UpdateVector(Rls* r, double err)
    {
        double* g = stackalloc double[MAX], k = stackalloc double[MAX];
        double* w = r->W, h = r->H, p = r->P;
        int n = r->N, V = Vector<double>.Count;

        /* g = P h; every element is summed up in the order of j */
        for (int i = 0; i < n; i += 4 * V)
        {
            Vector<double> a0 = Vector<double>.Zero, a1 = a0, a2 = a0, a3 = a0;
            double* pj = p + i;
            for (int j = 0; j < n; j++, pj += MAX)
            {
                Vector<double> hj = new(h[j]);
                a0 += Vector.Load(pj) * hj;
                a1 += Vector.Load(pj + V) * hj;
                a2 += Vector.Load(pj + 2 * V) * hj;
                a3 += Vector.Load(pj + 3 * V) * hj;
            }
            Vector.Store(a0, g + i);
            Vector.Store(a1, g + i + V);
            Vector.Store(a2, g + i + 2 * V);
            Vector.Store(a3, g + i + 3 * V);
        }
        double d = LAMBDA, tr = 0;
        for (int i = 0; i < n; i++) d += h[i] * g[i];
        Vector<double> dv = new(d), ev = new(err);
        for (int i = 0; i < n; i += V)
        {
            Vector<double> gi = Vector.Load(g + i);
            Vector.Store(Vector.Load(w + i) + gi * ev / dv, w + i);
            Vector.Store(gi / dv, k + i);
        }
        /* P = (P - k g') / lambda. The scalar code computes whole rows, then copies the lower triangle to the
         * upper one. P is exactly symmetric before, so swapping k and g right of the diagonal is the same. */
        Vector<double> inv = new(INV_LAMBDA), iota = new(Iota);
        for (int i = 0; i < n; i++)
        {
            double* pi = p + i * MAX;
            Vector<double> ki = new(k[i]), gi = new(g[i]);
            int j = 0;
            for (; j + V <= i + 1; j += V) Vector.Store((Vector.Load(pi + j) - ki * Vector.Load(g + j)) * inv, pi + j);
            if (j <= i)
            {
                Vector<long> left = Vector.LessThanOrEqual(iota, new Vector<double>(i - j));
                Vector<double> t = Vector.ConditionalSelect(left, ki * Vector.Load(g + j), Vector.Load(k + j) * gi);
                Vector.Store((Vector.Load(pi + j) - t) * inv, pi + j);
                j += V;
            }
            for (; j < n; j += V) Vector.Store((Vector.Load(pi + j) - Vector.Load(k + j) * gi) * inv, pi + j);
        }
        for (int i = 0; i < n; i++) tr += p[i * MAX + i];
        if (Degenerate(tr, w[0])) Init(r, n);
    }
}

/// <summary>8-bit pixels: rows of <c>row</c> bytes, <c>bpp</c> bytes per pixel.</summary>
internal static unsafe class Pix
{
    public const int ERR = 32768;               /* ring of recent prediction errors; longer than any row */
    public const uint ROW_MAX = 16383;
    public static ReadOnlySpan<byte> BPP => [0, 1, 3, 4]; /* top two bits of a pixel parameter */
    public static uint PAR(uint row, uint cls) => cls << 14 | row;

    /// <summary>Fills off (24 entries) and returns the number of neighbours.</summary>
    public static int Offsets(long* off, long row, long bpp)
    {
        int n = 0;
        ReadOnlySpan<long> same = [bpp, 2 * bpp, row, row + bpp, row - bpp, 2 * row, row - 2 * bpp, 2 * row - bpp, 3 * bpp, row + 2 * bpp];
        for (int i = 0; i < (bpp == 1 ? 10 : 8); i++) off[n++] = same[i];
        for (long k = 1; k < bpp; k++) { off[n++] = k; off[n++] = row + k; off[n++] = bpp + k; }
        return n;
    }
    public static double Predict(Rls* r, byte* s, long pos, long lim, long* off, int n)
    {
        if (r->N != n + 1) Rls.Init(r, n + 1);
        double def = pos > lim ? s[pos - 1] : 128;
        double* h = r->H;
        for (int i = 0; i < n; i++) h[i] = (pos >= lim + off[i] ? s[pos - off[i]] : def) - 128;
        h[n] = 16;
        double pd = Rls.Predict(r) + 128;
        return !(pd > 0) ? 0 : pd > 255 ? 255 : pd;
    }
    /// <summary>8 x the mean prediction error around pos.</summary>
    public static int Energy(ushort* er, long pos, long row, long bpp) =>
        er[(pos - row) & (ERR - 1)] * 2 + er[(pos - row - bpp) & (ERR - 1)] + er[(pos - row + bpp) & (ERR - 1)] +
        er[(pos - bpp) & (ERR - 1)] * 3 + er[(pos - 1) & (ERR - 1)];
}
