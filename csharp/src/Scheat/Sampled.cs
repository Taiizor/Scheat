// Sampled signals: audio, sensor data, medical images, photographs (sampled.c).
// Predict the next sample with RLS, then code the error adaptively.
// Copyright (c) 2026 Taiizor. MIT License.
using System;
using static Scheat.Common;

namespace Scheat;

/// <summary>The signal coder. Parameter of SEG_MONO / SEG_STEREO segments: bits 0-12 image width in samples
/// (mono only; 0: not an image), bit 13 big-endian samples, bit 14 24-bit samples instead of 16, bits 15-17
/// offset of the first complete sample (frame) in the segment. SEG_PIX8: Pix.PAR(row, class).</summary>
internal sealed unsafe class Sig
{
    public const uint WMAX = 4096, BE = 1u << 13, S24 = 1u << 14;
    public static uint PHASE(uint p) => p << 15;

    private const int NCTX = 104, NLEN = 28;
    private const int MONO_N = 20;      /* past samples used for one channel */
    private const int OWN_N = 20;       /* two channels: from the same channel ... */
    private const int OTHER_N = 12;     /* ... and from the other one */
    private const int IMG_LEFT = 8;     /* images: pixels to the left, */
    private const int IMG_UP = 3;       /* +-3 around the pixel above, */
    private const int IMG_UP2 = 2;      /* +-2 around the pixel two rows above */

    /// <summary>One independent model per kind of signal.</summary>
    private sealed class Channel
    {
        private readonly Block _mem = new(4 * Rls.SIZE + 2 * Rls.MAX * sizeof(double) + Pix.ERR * sizeof(ushort));
        public readonly Rls* R;                 /* 4 */
        public readonly double* Past;           /* [2][Rls.MAX] */
        public readonly ushort* Err;            /* [Pix.ERR] */
        public readonly int[] Avg = [16 << 8, 16 << 8, 16 << 8, 16 << 8]; /* mean |error|, 8 fraction bits */
        public readonly Prob[] Len = Prob.New(NCTX * NLEN), Man = Prob.New(NCTX * NLEN * 8), Low = Prob.New(NLEN * NLEN);

        public Channel()
        {
            R = (Rls*)_mem.P;
            Past = (double*)(_mem.P + 4 * Rls.SIZE);
            Err = (ushort*)(Past + 2 * Rls.MAX);
            for (int i = 0; i < 4; i++) Rls.Init(R + i, MONO_N);
        }
    }
    private long _lim;
    private readonly Channel?[] _k = new Channel?[SEG_KINDS];

    public static bool ParOk(int kind, uint par)
    {
        if (kind == SEG_PIX8) return par >> 14 >= 1 && par >> 14 <= 3 && (par & 16383) >= 32;
        uint w = par & 8191, ph = par >> 15;
        if (par >> 18 != 0 || ph >= ((par & S24) != 0 ? 3u : 2u) * (kind == SEG_STEREO ? 2u : 1u)) return false;
        if (w != 0 && (kind != SEG_MONO || w < 32 || w > WMAX || (par & S24) != 0)) return false;
        return true;
    }

    /// <summary>Context from the expected size of the error: four steps per octave.</summary>
    private static int SizeCtx(int avg)
    {
        uint v = (uint)avg + 64;
        int n = Ilog2(v);
        return (n - 6) * 4 + (int)(v >> (n - 2) & 3);
    }
    private static uint CodeResidual(Channel k, Rc c, int ctx, uint v)
    {
        uint u = v + 1, r = 1;
        int n = Ilog2(u), i = 0, node = 1;
        Span<Prob> len = k.Len.AsSpan(ctx * NLEN, NLEN);
        while (i < NLEN - 1 && c.Prob(ref len[i], n > i)) i++;
        n = i;
        Span<Prob> man = k.Man.AsSpan((ctx * NLEN + n) * 8, 8), low = k.Low.AsSpan(n * NLEN, NLEN);
        for (i = n - 1; i >= 0; i--)
        {
            int b = (int)(u >> i & 1);
            if (node < 8) { b = c.Prob(ref man[node], b); node = node * 2 + b; }
            else b = c.Prob(ref low[i], b);
            r = r * 2 + (uint)b;
        }
        return r - 1;
    }
    private static uint Zigzag(int e) => e >= 0 ? (uint)e * 2 : (uint)-(long)e * 2 - 1;
    private static int Unzigzag(uint z) => (z & 1) != 0 ? -(int)((z + 1) / 2) : (int)(z / 2);
    private static void Track(Channel k, int ch, long t, int e)
    {
        int m = e < 0 ? -e : e;
        k.Err[t & (Pix.ERR - 1)] = (ushort)(m < 65535 ? m : 65535);
        if (m > 4194303) m = 4194303;
        k.Avg[ch] += ((m << 8) - k.Avg[ch] + 8) >> 4;
    }

    private static void PixCode(Channel k, Rc c, byte* s, long a, long end, long row, long bpp, long lim)
    {
        long* off = stackalloc long[24];
        int n = Pix.Offsets(off, row, bpp);
        for (; a < end; a++)
        {
            int ch = (int)(a % bpp);
            double pd = Pix.Predict(k.R + ch, s, a, lim, off, n);
            int pred = (int)(pd + 0.5), x = c.Mode == Rc.DEC ? 0 : s[a], ea = k.Avg[ch];
            if (a >= lim + row + bpp) ea = (ea + Pix.Energy(k.Err, a, row, bpp) * 32) / 2;
            uint z = CodeResidual(k, c, SizeCtx(ea), Zigzag(x - pred));
            if (c.Mode == Rc.DEC) { x = (pred + Unzigzag(z)) & 255; s[a] = (byte)x; }
            Track(k, ch, a, x - pred);
            Rls.Update(k.R + ch, x - pd);
        }
    }

    private static int GetSample(byte* p, uint par)
    {
        uint v;
        if ((par & S24) != 0)
        {
            v = (par & BE) != 0 ? (uint)p[0] << 16 | (uint)p[1] << 8 | p[2] : (uint)p[2] << 16 | (uint)p[1] << 8 | p[0];
            return (int)(v ^ 0x800000) - 0x800000;
        }
        v = (par & BE) != 0 ? (uint)p[0] << 8 | p[1] : (uint)p[1] << 8 | p[0];
        return (int)(v ^ 0x8000) - 0x8000;
    }
    private static void PutSample(byte* p, uint par, int x)
    {
        int n = (par & S24) != 0 ? 3 : 2;
        for (int i = 0; i < n; i++) p[(par & BE) != 0 ? n - 1 - i : i] = (byte)((uint)x >> (8 * i));
    }
    private static void RawBytes(Rc c, byte* s, long a, long end)
    {
        for (; a < end; a++)
        {
            uint v = c.Bits(8, c.Mode == Rc.DEC ? 0u : s[a]);
            if (c.Mode == Rc.DEC) s[a] = (byte)v;
        }
    }

    /// <summary>Codes s[a, end). s must hold everything since the last call with cont = false. cont: this range
    /// directly follows the previous one, with the same parameters.</summary>
    public void Code(Rc c, byte* s, long a, long end, int kind, uint par, bool cont)
    {
        Channel k = _k[kind] ??= new Channel();
        if (!cont) _lim = a;
        long lim = _lim;                        /* earlier bytes belong to something else */
        if (kind == SEG_PIX8)
        {
            PixCode(k, c, s, a, end, par & 16383, Pix.BPP[(int)(par >> 14)], lim);
            GC.KeepAlive(k);
            return;
        }

        int w = (par & S24) != 0 ? 3 : 2, nch = kind == SEG_STEREO ? 2 : 1, frame = w * nch;
        long row = (par & 8191) * w;
        int top = (par & S24) != 0 ? 8388607 : 32767;
        int n = nch == 2 ? OWN_N + OTHER_N : row != 0 ? IMG_LEFT + 2 * IMG_UP + 1 + 2 * IMG_UP2 + 1 : MONO_N;
        int own = nch == 2 ? OWN_N : row != 0 ? IMG_LEFT : MONO_N;
        /* a segment may start in the middle of a sample */
        long first = Math.Min(a + (par >> 15), end), last = first + (end - first) / frame * frame;
        RawBytes(c, s, a, first);
        for (int i = 0; i < nch; i++) if (k.R[i].N != n) Rls.Init(k.R + i, n);
        long t = first / w;                     /* sample number, only used relative to itself */
        for (a = first; a < last; a += w, t++)
        {
            int ch = nch == 2 ? (int)((a - first) / w & 1) : 0;
            Rls* r = k.R + ch;
            double* past = k.Past + ch * Rls.MAX, h = r->H;
            int ea = k.Avg[ch];
            new ReadOnlySpan<double>(past, own).CopyTo(new Span<double>(h, own));
            if (nch == 2) new ReadOnlySpan<double>(k.Past + (1 - ch) * Rls.MAX, OTHER_N).CopyTo(new Span<double>(h + OWN_N, OTHER_N));
            else if (row != 0)
            {
                h += IMG_LEFT;
                double def = k.Past[0];
                for (int d = IMG_UP; d >= -IMG_UP; d--)
                { /* a + d samples, one row up */
                    long back = row - d * (long)w;
                    *h++ = a >= lim + back ? GetSample(s + a - back, par) : def;
                }
                for (int d = IMG_UP2; d >= -IMG_UP2; d--)
                {
                    long back = 2 * row - d * (long)w;
                    *h++ = a >= lim + back ? GetSample(s + a - back, par) : def;
                }
                if (a >= lim + row + w)
                {
                    long W = row / w;
                    ea = (ea + (k.Err[(t - W) & (Pix.ERR - 1)] * 2 + k.Err[(t - W - 1) & (Pix.ERR - 1)] + k.Err[(t - W + 1) & (Pix.ERR - 1)]) * 64) / 2;
                }
            }
            double pd = Rls.Predict(r);
            if (!(pd > -(double)top - 1)) pd = -(double)top - 1;
            if (pd > top) pd = top;
            int pred = (int)(pd + 8388608.5) - 8388608;
            int x = c.Mode == Rc.DEC ? 0 : GetSample(s + a, par);
            uint z = CodeResidual(k, c, SizeCtx(ea), Zigzag(x - pred));
            if (c.Mode == Rc.DEC)
            {
                PutSample(s + a, par, pred + Unzigzag(z));
                x = GetSample(s + a, par);
            }
            Track(k, ch, t, x - pred);
            Rls.Update(r, x - pd);
            new ReadOnlySpan<double>(past, Rls.MAX - 1).CopyTo(new Span<double>(past + 1, Rls.MAX - 1));
            past[0] = x;
        }
        RawBytes(c, s, last, end);
        GC.KeepAlive(k);
    }
}
