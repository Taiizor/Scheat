// Finds uncompressed pictures and sound, so that the right predictor is used (media.c).
// Wrong guesses only cost compression, never correctness.
// Copyright (c) 2026 Taiizor. MIT License.
using System;
using static Scheat.Common;

namespace Scheat;

/// <summary>A region known to be uncompressed pixels or audio (found by the parsers).</summary>
internal struct Hint
{
    public long A, End;
    public uint Par;
    public byte Kind;
}
/// <summary>A change of the data; a list of them is sorted by At.</summary>
internal readonly record struct Edit(long At, long Del, long Ins);
/// <summary>The part of the data from A to before End.</summary>
internal readonly record struct Part(long A, long End);

internal sealed class Hints
{
    private Hint[] _h = new Hint[16];
    public int N;

    public void Add(long a, long end, int kind, uint par)
    {
        if (N == _h.Length) Array.Resize(ref _h, N * 2);
        _h[N++] = new Hint { A = a, End = end, Kind = (byte)kind, Par = par };
    }
    /// <summary>Regions of machine code.</summary>
    public void AddCode(System.Collections.Generic.List<(long A, long End, uint Par)> list)
    {
        foreach ((long a, long end, uint par) in list) Add(a, end, SEG_GEN, par);
        Sort();
    }
    public void Pixels(long a, long end, long row, long bpp)
    {
        if (row < 32 || row > Pix.ROW_MAX || end < a + 2 * row) return;
        uint cls = bpp == 1 ? 1u : bpp == 3 ? 2u : bpp == 4 ? 3u : 0;
        Add(a, end, cls != 0 ? SEG_PIX8 : SEG_GEN, Pix.PAR((uint)row, cls));
    }
    public void Remap(ReadOnlySpan<Edit> ed)
    {
        int k = 0, o = 0;
        long shift = 0;
        for (int i = 0; i < N; i++)
        {
            Hint x = _h[i];
            while (k < ed.Length && ed[k].At + ed[k].Del <= x.A) { shift += ed[k].Ins - ed[k].Del; k++; }
            if (k < ed.Length && ed[k].At < x.End)
            {
                if (x.Par < PAR_CODE) continue;                     /* touched: forget it */
                if (ed[k].At < x.A) x.A = ed[k].At + ed[k].Ins;     /* but code stays code */
                x.A += shift;
                for (; k < ed.Length && ed[k].At + ed[k].Del <= x.End; k++) shift += ed[k].Ins - ed[k].Del;
                if (k < ed.Length) x.End = Math.Min(x.End, ed[k].At);
                x.End += shift;
            }
            else
            {
                x.A += shift;
                x.End += shift;
            }
            _h[o++] = x;
        }
        N = o;
    }
    public void Sort()
    { /* nearly sorted already: insertion sort, then drop overlaps */
        for (int i = 1; i < N; i++)
        {
            Hint x = _h[i];
            int k = i;
            for (; k != 0 && _h[k - 1].A > x.A; k--) _h[k] = _h[k - 1];
            _h[k] = x;
        }
        int o = 0;
        for (int i = 0; i < N; i++) if (o == 0 || _h[i].A >= _h[o - 1].End) _h[o++] = _h[i];
        N = o;
    }
    /// <summary>The hint that covers most of [a, end), if any.</summary>
    public bool At(long a, long end, out Hint hint)
    {
        int lo = 0, hi = N;
        while (lo < hi) { int m = (lo + hi) / 2; if (_h[m].End <= a) lo = m + 1; else hi = m; }
        for (; lo < N && _h[lo].A < end; lo++)
        {
            hint = _h[lo];
            if ((Math.Min(hint.End, end) - Math.Max(hint.A, a)) * 10 >= (end - a) * 8) return true;
        }
        hint = default;
        return false;
    }
}

internal static class Media
{
    /* The parsers return the size of what they found at i, or 0. t: the data from i on. */
    private static long Bmp(ReadOnlySpan<byte> t, long i, Hints h)
    {
        if (t.Length < 54 || Le32(t, 6) != 0) return 0;
        uint off = Le32(t, 10), hs = Le32(t, 14), w = Le32(t, 18), bits = Le16(t, 28), cmp = Le32(t, 30), ht = Le32(t, 22);
        if (ht >> 31 != 0) ht = 0u - ht;                            /* top-down rows */
        if (hs < 40 || hs > 124 || Le16(t, 26) != 1 || (bits != 8 && bits != 24 && bits != 32) || (cmp != 0 && cmp != 3)) return 0;
        if (w == 0 || w > 16384 || ht == 0 || ht > 65535 || off < hs) return 0;
        long row = ((long)w * bits + 31) / 32 * 4;
        if (off + row * ht > t.Length) return 0;
        h.Pixels(i + off, i + off + row * ht, row, bits / 8);
        return off + row * ht;
    }
    private static long Pnm(ReadOnlySpan<byte> t, long i, Hints h)
    { /* P5: grey, P6: RGB */
        long bpp = t[1] == '6' ? 3 : 1;
        int p = 2, n = t.Length;
        Span<long> v = stackalloc long[3];
        for (int k = 0; k < 3; k++)
        {
            while (p < n && (t[p] == ' ' || t[p] == '\n' || t[p] == '\t' || t[p] == '\r')) p++;
            if (p < n && t[p] == '#')
            { /* comment */
                while (p < n && t[p] != '\n') if (++p > 200) return 0;
                k--;
                continue;
            }
            int start = p;
            for (v[k] = 0; p < n && t[p] >= '0' && t[p] <= '9' && v[k] < 100000; p++) v[k] = v[k] * 10 + t[p] - '0';
            if (p == start || p > 200) return 0;
        }
        p++;
        if (v[2] != 255 || v[0] == 0 || v[1] == 0 || p > n || v[0] * v[1] * bpp > n - p) return 0;
        h.Pixels(i + p, i + p + v[0] * v[1] * bpp, v[0] * bpp, bpp);
        return p + v[0] * v[1] * bpp;
    }
    private static long Wav(ReadOnlySpan<byte> t, long i, Hints h)
    {
        long n = t.Length;
        if (n < 44 || !At(t, 8, "WAVEfmt "u8)) return 0;
        uint fl = Le32(t, 16), tag = Le16(t, 20), ch = Le16(t, 22), bits = Le16(t, 34);
        if (fl < 16 || fl > 64 || (tag != 1 && tag != 0xfffe) || ch < 1 || ch > 2 || (bits != 16 && bits != 24)) return 0;
        long p = 20 + fl;
        for (int k = 0; k < 64 && p + 8 <= n; k++)
        {
            long l = Le32(t, p + 4);
            if (At(t, p, "data"u8))
            {
                long a = p + 8, end = l > n - a ? n : a + l;        /* streams with an unknown length say 0xffffffff */
                if (end - a > 4096) h.Add(i + a, i + end, ch == 2 ? SEG_STEREO : SEG_MONO, bits == 24 ? Sig.S24 : 0);
                return end;
            }
            if (l > n - p - 8) return 0;
            p += 8 + l + (l & 1);
        }
        return 0;
    }
    /// <summary>work: strips we may still visit.</summary>
    private static long Tiff(ReadOnlySpan<byte> t, long i, Hints h, ref long work)
    {
        long m = t.Length;
        bool be = t[0] == 'M';
        static uint U16(ReadOnlySpan<byte> t, bool be, long o) => be ? Be16(t, o) : Le16(t, o);
        static uint U32(ReadOnlySpan<byte> t, bool be, long o) => be ? Be32(t, o) : Le32(t, o);
        long ifd = U32(t, be, 4);
        if (ifd < 8 || ifd + 2 > m) return 0;
        uint cnt = U16(t, be, ifd);
        if (cnt < 8 || cnt > 200 || ifd + 2 + 12L * cnt > m) return 0;
        uint w = 0, ht = 0, bits = 1, comp = 1, spp = 1, planar = 1, ns = 0, sizes = 0;
        long so = 0, sc = 0;
        for (uint k = 0; k < cnt; k++)
        {
            long o = ifd + 2 + 12L * k;
            uint tag = U16(t, be, o), type = U16(t, be, o + 2), c = U32(t, be, o + 4), v = type == 3 ? U16(t, be, o + 8) : U32(t, be, o + 8);
            long at = (type == 3 ? 2 : 4) * (long)c <= 4 ? o + 8 : U32(t, be, o + 8);
            if (tag == 256) w = v;
            else if (tag == 257) ht = v;
            else if (tag == 258) bits = c > 2 ? (at + 2 <= m ? U16(t, be, at) : 0) : U16(t, be, o + 8);
            else if (tag == 259) comp = v;
            else if (tag == 273 && type == 4) { so = at; ns = c; }
            else if (tag == 277) spp = v;
            else if (tag == 279) { sc = at; sizes = c | (type == 3 ? 1u << 31 : 0); }
            else if (tag == 284) planar = v;
        }
        if (comp != 1 || planar != 1 || w == 0 || ht == 0 || w > 65535 || ht > 65535 || ns == 0 || (sizes & 0x7fffffff) != ns || (bits != 8 && bits != 16)) return 0;
        bool is16 = sizes >> 31 != 0;
        if (so + 4L * ns > m || sc + (is16 ? 2 : 4) * (long)ns > m) return 0;
        long row = (long)w * spp * (bits / 8);
        if (ns > work) return 0;
        work -= ns;
        long a = U32(t, be, so), end = a;                           /* merge strips that follow each other */
        for (uint k = 0; k < ns; k++)
        {
            long o = U32(t, be, so + 4L * k), l = is16 ? U16(t, be, sc + 2L * k) : U32(t, be, sc + 4L * k);
            if (o != end || l > m - Math.Min(o, m)) return 0;
            end += l;
        }
        if (bits == 8) h.Pixels(i + a, i + end, row, spp);
        else if (spp == 1 && w >= 32 && w <= Sig.WMAX && end - a > 4096) h.Add(i + a, i + end, SEG_MONO, w | (be ? Sig.BE : 0) | Sig.PHASE((uint)(i + a) & 1));
        return a < 8 ? 0 : 4;
    }

    /// <summary>BMP, PNM, TIFF, WAV.</summary>
    public static void Scan(ReadOnlySpan<byte> b, Hints h)
    {
        long work = b.Length / 4 + 65536;
        for (long i = 0; i + 64 < b.Length;)
        {
            long l = 0;
            ReadOnlySpan<byte> t = b[(int)i..];
            byte c0 = t[0], c1 = t[1];
            if (c0 == 'B' && c1 == 'M') l = Bmp(t, i, h);
            else if (c0 == 'R' && t.StartsWith("RIFF"u8)) l = Wav(t, i, h);
            else if (c0 == 'P' && (c1 == '5' || c1 == '6') && (t[2] == '\n' || t[2] == ' ')) l = Pnm(t, i, h);
            else if ((c0 == 'I' && t.StartsWith("II*\0"u8)) || (c0 == 'M' && t.StartsWith("MM\0*"u8))) l = Tiff(t, i, h, ref work);
            i += l != 0 ? l : 1;
        }
    }
}
