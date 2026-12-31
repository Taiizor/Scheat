// The recompression layer: finds compressed streams inside the data (ZIP, PDF, PNG, gzip, JPEG,
// GIF, base64 ...), replaces them by their uncompressed content, and records how to rebuild every
// one of them bit for bit (recompress.c).
// Copyright (c) 2026 Taiizor. MIT License.
using System;
using System.Buffers.Binary;
using System.Threading;
using static Scheat.Common;

namespace Scheat;

/// <summary>One compressed stream inside the data (Stream in the C code).</summary>
internal struct Found
{
    public long Org, Orglen;            /* place in the original data */
    public long N;                      /* size of the replacement in the output */
    public long Comp;                   /* deflate: size of the bare stream */
    public long Scratch;                /* extra memory needed to rebuild it */
    public byte[]? Raw;                 /* the replacement (compressing) or the rebuilt bytes (decompressing) */
    public long Off;                    /* decompressing: place of the replacement in t */
    public uint A, Row, Bpp;            /* A: IDAT size, JPEG size, base64 line length */
    public uint Hrow, Hbpp;             /* compressing only: pixels without PNG filters */
    public byte Kind, Wbits, Preset, Cmf, Flg, P; /* P: JPEG fill bit, GIF code size, base64 line ending */
    public bool Ok, Newbatch;
}

internal static unsafe class Recompress
{
    private const int K_DEFLATE = 0, K_ZLIB = 1, K_PNG = 2, K_JPEG = 3, K_GIF = 4, K_BASE64 = 5, K_COUNT = 6;
    private const int MIN_RAW = 32;
    private const long BATCH = 2 << 20;             /* streams are processed in parallel batches of this much work */

    private sealed class Streams
    {
        public Found[] S = [];
        public int N;

        public ref Found Add()
        {
            if (N == S.Length) Array.Resize(ref S, N * 2 + 64);
            return ref S[N++];
        }
    }
    private sealed class Batch
    {
        public int I0, I1;
        public Buf Out = new();                     /* compressing: the coded stream */
        public int In, InN;                         /* decompressing: its place */
    }

    // ---------- PNG ----------
    private static int Paeth(int a, int b, int c)
    {
        int p = a + b - c, x = Math.Abs(p - a), y = Math.Abs(p - b), z = Math.Abs(p - c);
        return x <= y && x <= z ? a : y <= z ? b : c;
    }
    /* px: the plain pixels of a row, z: the filtered ones, up: the row above or all zero */
    private static void UnfilterRow(int f, ReadOnlySpan<byte> z, Span<byte> px, ReadOnlySpan<byte> up, int bpp)
    {
        z = z[..px.Length];
        up = up[..px.Length];
        if (f == 1) for (int x = 0; x < px.Length; x++) px[x] = (byte)(z[x] + (x >= bpp ? px[x - bpp] : 0));
        else if (f == 2) for (int x = 0; x < px.Length; x++) px[x] = (byte)(z[x] + up[x]);
        else if (f == 3) for (int x = 0; x < px.Length; x++) px[x] = (byte)(z[x] + ((x >= bpp ? px[x - bpp] : 0) + up[x]) / 2);
        else if (f == 4) for (int x = 0; x < px.Length; x++) px[x] = (byte)(z[x] + (x >= bpp ? Paeth(px[x - bpp], up[x], up[x - bpp]) : Paeth(0, up[x], 0)));
        else z.CopyTo(px);
    }
    private static void FilterRow(int f, ReadOnlySpan<byte> px, Span<byte> z, ReadOnlySpan<byte> up, int bpp)
    {
        z = z[..px.Length];
        up = up[..px.Length];
        if (f == 1) for (int x = 0; x < px.Length; x++) z[x] = (byte)(px[x] - (x >= bpp ? px[x - bpp] : 0));
        else if (f == 2) for (int x = 0; x < px.Length; x++) z[x] = (byte)(px[x] - up[x]);
        else if (f == 3) for (int x = 0; x < px.Length; x++) z[x] = (byte)(px[x] - ((x >= bpp ? px[x - bpp] : 0) + up[x]) / 2);
        else if (f == 4) for (int x = 0; x < px.Length; x++) z[x] = (byte)(px[x] - (x >= bpp ? Paeth(px[x - bpp], up[x], up[x - bpp]) : Paeth(0, up[x], 0)));
        else px.CopyTo(z);
    }
    /// <summary>Scanlines (filter type + filtered bytes) -> all filter types, then plain pixels. Null: not possible.</summary>
    private static byte[]? PngUnfilter(ReadOnlySpan<byte> raw, int row, int bpp)
    {
        int h = raw.Length / (row + 1);
        for (int y = 0; y < h; y++) if (raw[y * (row + 1)] > 4) return null;
        byte[] o = GC.AllocateUninitializedArray<byte>(raw.Length), zero = new byte[row];
        for (int y = 0; y < h; y++)
        {
            int f = o[y] = raw[y * (row + 1)];
            ReadOnlySpan<byte> up = y > 0 ? o.AsSpan(h + (y - 1) * row, row) : zero;
            UnfilterRow(f, raw.Slice(y * (row + 1) + 1, row), o.AsSpan(h + y * row, row), up, bpp);
        }
        return o;
    }
    /// <summary>The opposite. t is not empty, its length a multiple of row + 1.</summary>
    private static byte[] PngRefilter(ReadOnlySpan<byte> t, int row, int bpp)
    {
        int h = t.Length / (row + 1);
        byte[] o = GC.AllocateUninitializedArray<byte>(t.Length), zero = new byte[row];
        for (int y = 0; y < h; y++)
        {
            int f = o[y * (row + 1)] = t[y];
            ReadOnlySpan<byte> up = y > 0 ? t.Slice(h + (y - 1) * row, row) : zero;
            FilterRow(f, t.Slice(h + y * row, row), o.AsSpan(y * (row + 1) + 1, row), up, bpp);
        }
        return o;
    }
    /// <summary>Joins consecutive IDAT chunks. They must be equally long, except for the last one. seen: bytes looked at.</summary>
    private static byte[]? PngGather(ReadOnlySpan<byte> b, long p, out long end, out uint chunk, out long seen)
    {
        long n = b.Length, q = p, k = 0;
        uint first = Be32(b, p), last = first;
        end = seen = 0;
        chunk = first;
        while (q + 12 <= n && At(b, q + 4, "IDAT"u8))
        {
            uint l = Be32(b, q);
            seen = q - p + 12;
            if (l > n - q - 12 || l == 0 || (q > p && last != first) || l > first) return null;
            seen += l;
            if (Crc32(b.Slice((int)q + 4, (int)l + 4)) != Be32(b, q + 8 + l)) return null;
            last = l;
            k += l;
            q += 12 + (long)l;
        }
        if (k == 0) return null;
        byte[] z = GC.AllocateUninitializedArray<byte>((int)k);
        int zn = 0;
        for (long a = p; a < q;)
        {
            int l = (int)Be32(b, a);
            b.Slice((int)a + 8, l).CopyTo(z.AsSpan(zn));
            zn += l;
            a += 12 + (long)l;
        }
        end = q;
        return z;
    }

    // ---------- PDF ----------
    /// <summary>The number behind the first occurrence of key in d.</summary>
    private static long PdfNum(ReadOnlySpan<byte> d, ReadOnlySpan<byte> key)
    {
        if (d.Length <= key.Length) return 0;
        int i = d[..^1].IndexOf(key);               /* as in the C code: not at the very end */
        if (i < 0) return 0;
        long v = 0;
        i += key.Length;
        while (i < d.Length && d[i] == ' ') i++;
        while (i < d.Length && d[i] >= '0' && d[i] <= '9' && v < 100000) v = v * 10 + d[i++] - '0';
        return v;
    }
    /// <summary>An image XObject tells its size in the dictionary in front of the stream.</summary>
    private static void PdfImage(ReadOnlySpan<byte> b, long at, ref Found s)
    {
        long from = at > 1500 ? at - 1500 : 0;
        if (at > from + 3)
        {
            int o = b[((int)from + 1)..(int)at].LastIndexOf("obj"u8);
            if (o >= 0) from += 1 + o + 3;
        }
        ReadOnlySpan<byte> d = b[(int)from..(int)at];
        long w = PdfNum(d, "/Width"u8), h = PdfNum(d, "/Height"u8);
        if (w == 0 || h == 0) return;
        for (long p = 1; p <= 4; p++)
        {
            if (p == 2) continue;
            if (w * p * h == s.N) { s.Hrow = (uint)(w * p); s.Hbpp = (uint)p; return; }
            if ((w * p + 1) * h == s.N) { s.Row = (uint)(w * p); s.Bpp = (uint)p; return; }
        }
    }

    // ---------- base64 ----------
    private static ReadOnlySpan<byte> B64 => "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"u8;
    private static readonly sbyte[] B64Tab = MakeB64();
    private static sbyte[] MakeB64()
    {
        sbyte[] t = new sbyte[256];
        Array.Fill(t, (sbyte)-1);
        for (int i = 0; i < 64; i++) t[B64[i]] = (sbyte)i;
        return t;
    }
    private static int B64Val(byte c) => B64Tab[c];
    private static long B64Len(long n, long line, bool crlf)
    { /* encoded size of n bytes */
        long c = (n + 2) / 3 * 4;
        return c + (line != 0 && c != 0 ? (c - 1) / line * (crlf ? 2 : 1) : 0);
    }
    /// <summary>o has exactly B64Len bytes.</summary>
    private static void B64Encode(ReadOnlySpan<byte> s, long line, bool crlf, Span<byte> o)
    {
        long col = 0;
        int at = 0;
        ReadOnlySpan<byte> abc = B64;
        for (; !s.IsEmpty; s = s[Math.Min(3, s.Length)..])
        {
            uint v = (uint)s[0] << 16 | (s.Length > 1 ? (uint)s[1] << 8 : 0) | (s.Length > 2 ? s[2] : 0u);
            for (int k = 0; k < 4; k++)
            {
                if (line != 0 && col == line) { if (crlf) o[at++] = (byte)'\r'; o[at++] = (byte)'\n'; col = 0; }
                o[at++] = k > s.Length && k > 1 ? (byte)'=' : abc[(int)(v >> (18 - 6 * k) & 63)];
                col++;
            }
        }
    }
    private static bool Crlf(ReadOnlySpan<byte> b, long p) => p + 1 < b.Length && b[(int)p] == '\r' && b[(int)p + 1] == '\n';
    private static void CountKinds(ReadOnlySpan<byte> t, Span<uint> seen, ref int kinds)
    {
        foreach (byte c in t)
        {
            uint m = 1u << (c & 31);
            if ((seen[c >> 5] & m) == 0) kinds++;
            seen[c >> 5] |= m;
        }
    }
    /// <summary>Text at b[i] that is certainly base64: long, varied, regular lines. Decoded into s.Raw.
    /// seenN: characters looked at.</summary>
    private static bool B64Find(ReadOnlySpan<byte> b, long i, ref Found s, out long seenN)
    {
        long n = b.Length, p = i;
        Span<uint> seen = stackalloc uint[8];
        seen.Clear();
        int kinds = 0;
        while (p < n && B64Val(b[(int)p]) >= 0) p++;
        long line = p - i;
        bool crlf = false;
        seenN = line;
        if (line < 60) return false;
        CountKinds(b[(int)i..(int)Math.Min(p, i + 512)], seen, ref kinds);
        if (line >= 256 || (p < n && b[(int)p] == '=')) { if (line < 256) return false; line = 0; }
        else
        {
            if (line > 128 || line % 4 != 0) return false;
            crlf = Crlf(b, p);
            if (!crlf && !(p < n && b[(int)p] == '\n')) return false;
            while (p < n)
            { /* further lines */
                long q = p + (crlf ? 2 : 1);
                if (p >= i + 1024 && kinds < 40) return false; /* `kinds` is final: lists of hashes and the like */
                if (crlf ? !Crlf(b, p) : b[(int)p] != '\n') break;
                long r = q;
                while (r < n && r < q + line && B64Val(b[(int)r]) >= 0) r++;
                if (r == q) break;
                if (p < i + 1024) CountKinds(b[(int)q..(int)r], seen, ref kinds);
                p = r;
                seenN = p - i;
                if (r < q + line) break;
            }
        }
        if (kinds < 40) return false;
        /* padding, then whole groups of four only */
        long end = p, chars = 0;
        while (end < n && b[(int)end] == '=' && end < p + 2) end++;
        ReadOnlySpan<byte> text = b[(int)i..(int)end];
        foreach (byte c in text) if (c != '\r' && c != '\n') chars++;
        if (chars % 4 != 0 || chars < 256) return false;
        byte[] o = GC.AllocateUninitializedArray<byte>((int)(chars / 4 * 3));
        int w = 0, cnt = 0;
        uint acc = 0;
        foreach (byte c in text[..(int)(p - i)])
        {
            int v = B64Val(c);
            if (v < 0) continue;
            acc = acc << 6 | (uint)v;
            if (++cnt == 4) { o[w++] = (byte)(acc >> 16); o[w++] = (byte)(acc >> 8); o[w++] = (byte)acc; cnt = 0; acc = 0; }
        }
        if (cnt == 2) o[w++] = (byte)(acc >> 4);
        else if (cnt == 3) { o[w++] = (byte)(acc >> 10); o[w++] = (byte)(acc >> 2); }
        s.N = w;
        s.A = (uint)line;
        s.P = crlf ? (byte)1 : (byte)0;
        s.Org = i;
        s.Orglen = end - i;
        if (cnt == 1 || B64Len(s.N, line, crlf) != s.Orglen) return false;
        byte[] t = GC.AllocateUninitializedArray<byte>((int)s.Orglen);
        B64Encode(o.AsSpan(0, w), line, crlf, t);
        if (!text.SequenceEqual(t)) return false;
        s.Raw = o;
        return true;
    }

    // ---------- finding streams ----------
    private static bool ZlibHeaderAt(ReadOnlySpan<byte> b, long i)
    {
        int h0 = b[(int)i], h1 = b[(int)i + 1];
        return (h0 & 15) == 8 && h0 >> 4 < 8 && (h0 << 8 | h1) % 31 == 0 && (h1 & 32) == 0;
    }
    /* What a byte can be the start of. Bytes of class 0 only matter if IDAT follows. */
    private const byte C_B64 = 1, C_OTHER = 2;
    private static readonly byte[] Class = MakeClass();
    private static byte[] MakeClass()
    {
        byte[] t = new byte[256];
        for (int c = 0; c < 256; c++)
        {
            if (B64.Contains((byte)c)) t[c] |= C_B64;
            if (((c & 15) == 8 && c >> 4 < 8) || c is 0x89 or 'G' or 'P' or 0x1f or 0xff or 0x2c) t[c] |= C_OTHER;
        }
        return t;
    }

    /// <summary>Failed attempts are normal, but crafted data must not make them quadratic: after a budget proportional to
    /// the input is used up, only the streams found so far count.</summary>
    /// <summary>parts: where streams may start; in later passes only in what the pass before has unpacked.</summary>
    private static void Scan(ReadOnlySpan<byte> b, Part[] parts, long maxOut, Streams st)
    {
        long n = b.Length, total = 0, ihdr = 0, b64From = 0, budget = n * 8 + (64 << 20);
        Df d = new();
        DfParsed P = new();
        bool gifW = false;
        ReadOnlySpan<byte> channels = [1, 0, 3, 1, 2, 0, 4];
        int part = 0;
        for (long i = 0; total < maxOut && budget > 0;)
        {
            while (part < parts.Length && i >= parts[part].End) part++;
            if (part == parts.Length) break;
            i = Math.Max(i, parts[part].A);
            if (i + 8 >= n) break;
            byte c0 = b[(int)i], c1 = b[(int)i + 1], cls = Class[c0], c4 = b[(int)i + 4];
            if ((cls & C_OTHER) == 0 && c4 != 'I' && (cls == 0 || i < b64From || (i != 0 && B64Val(b[(int)i - 1]) >= 0))) { i++; continue; } /* nothing starts here */
            Found s = default;
            long q = 0;                             /* start of a deflate stream */
            ReadOnlySpan<byte> from = b;
            bool found = false;
            s.Wbits = 15;

            if (c0 == 0x89 && At(b, i + 1, "PNG\r\n\x1a\n"u8) && i + 33 < n) ihdr = i + 16;
            if (c0 == 'G' && At(b, i, "GIF8"u8)) gifW = true;
            if (c0 == 'P' && c1 == 'K' && b[(int)i + 2] == 3 && b[(int)i + 3] == 4 && i + 30 < n && b[(int)i + 8] == 8)
            {
                q = i + 30 + Le16(b, i + 26) + Le16(b, i + 28);
                s.Kind = K_DEFLATE;
            }
            else if (c0 == 0x1f && c1 == 0x8b && b[(int)i + 2] == 8 && b[(int)i + 3] < 32 && i + 18 < n)
            { /* gzip */
                int f = b[(int)i + 3];
                q = i + 10;
                if ((f & 4) != 0) q += 2 + Le16(b, q);
                for (int k = 8; k <= 16; k *= 2) if ((f & k) != 0) { while (q < n && b[(int)q] != 0) q++; q++; }
                if ((f & 2) != 0) q += 2;
                s.Kind = K_DEFLATE;
            }
            else if (c4 == 'I' && At(b, i + 4, "IDAT"u8))
            {
                byte[]? z = PngGather(b, i, out s.Orglen, out s.A, out long seen);
                if (z == null) budget -= seen;
                else if (z.Length > 6 && ZlibHeaderAt(z, 0)) { from = z; q = 2; s.Kind = K_PNG; }
            }
            else if (c0 == 0xff && c1 == 0xd8 && b[(int)i + 2] == 0xff)
            {
                Buf head = new();
                Jpeg? j = Jpeg.Parse(b[(int)i..], out int used, head);
                if (j != null)
                {
                    s.Kind = K_JPEG;
                    s.Scratch = j.CoefBytes;
                    s.Org = i;
                    s.Orglen = used;
                    s.A = (uint)used;
                    s.P = (byte)j.Pad;
                    s.Raw = head.B;
                    s.N = head.N;
                    found = true;
                }
                else budget -= used;
            }
            else if (gifW && c0 == 0x2c && i + 11 < n)
            { /* GIF image descriptor */
                int flags = b[(int)i + 9];
                long w = Le16(b, i + 5), lct = (flags & 128) != 0 ? 3L << ((flags & 7) + 1) : 0, at = i + 10 + lct;
                GifParsed g = new();
                if (w != 0 && at < n && GifModel.Parse(b[(int)at..], Math.Min(maxOut - total, w * Le16(b, i + 7) + 1), g))
                {
                    s.Kind = K_GIF;
                    s.Org = at;
                    s.Orglen = g.Used;
                    s.N = g.N;
                    s.P = (byte)g.Bits;
                    if ((flags >> 6 & 1) == 0) { s.Hrow = (uint)w; s.Hbpp = 1; } /* not interlaced */
                    g.Used = 0;
                    found = s.N >= MIN_RAW;
                }
                if (!found) budget -= g.Used + 64;
            }
            else if (ZlibHeaderAt(b, i))
            {
                q = i + 2;
                s.Kind = K_ZLIB;
            }
            if (!found && q == 0 && i >= b64From && B64Val(c0) >= 0 && (i == 0 || B64Val(b[(int)i - 1]) < 0))
            {
                long k = i, seen = 0;
                while (k < n && k < i + 60 && B64Val(b[(int)k]) >= 0) k++;
                if (k == i + 60 && B64Find(b, i, ref s, out seen)) { s.Kind = K_BASE64; found = true; }
                else if (seen != 0) b64From = i + seen; /* the following lines would fail in the same way */
                if (!found && !ZlibHeaderAt(b, i)) { i++; continue; }
            }
            bool tried = !found && q != 0 && q < from.Length;
            if (tried && d.Parse(P, from[(int)q..], maxOut - total) && P.N >= MIN_RAW && P.Used >= 24)
            {
                s.Comp = P.Used;
                s.N = P.N;
                found = true;
                if (s.Kind == K_DEFLATE) { s.Org = q; s.Orglen = P.Used; }
                else
                {
                    byte h0 = from[(int)q - 2];
                    bool ad = q + P.Used + 4 <= from.Length && Be32(from, q + P.Used) == Adler32(P.Raw.AsSpan(0, P.N));
                    s.Wbits = (byte)Math.Max((h0 >> 4) + 8, 9);
                    s.Cmf = h0;
                    s.Flg = from[(int)q - 1];
                    if (s.Kind == K_PNG)
                    {
                        found = ad && q + P.Used + 4 == from.Length;
                        s.Org = i;
                        s.Orglen -= i;
                        if (ihdr != 0 && b[(int)ihdr + 12] == 0)
                        { /* not interlaced: undo the scanline filters */
                            uint w = Be32(b, ihdr), ht = Be32(b, ihdr + 4);
                            int bits = b[(int)ihdr + 8], ct = b[(int)ihdr + 9];
                            if (ct < 7 && channels[ct] != 0 && w != 0 && ht != 0 && w < 1u << 24 && bits <= 16)
                            {
                                long row = ((long)w * bits * channels[ct] + 7) / 8;
                                if ((row + 1) * ht == P.N) { s.Row = (uint)row; s.Bpp = bits * channels[ct] < 8 ? 1u : (uint)(bits * channels[ct] / 8); }
                            }
                        }
                    }
                    else if (ad) { s.Org = q - 2; s.Orglen = P.Used + 6; PdfImage(b, i, ref s); }
                    else { s.Kind = K_DEFLATE; s.Wbits = 15; s.Org = q; s.Orglen = P.Used; found = P.N >= 512; }
                }
            }
            if (!found) { if (tried) budget -= P.N + 256; i++; continue; }
            st.Add() = s;
            total += s.N;
            i = s.Org + s.Orglen;
        }
    }

    // ---------- batches ----------
    private static long Work(in Found s) => s.Kind == K_JPEG ? s.Orglen * 8 : s.N;
    private static Batch[] MakeBatches(Streams st)
    {
        int k = 0;
        for (int i = 0; i < st.N; i++) if (i == 0 || st.S[i].Newbatch) k++;
        Batch[] b = new Batch[k];
        k = 0;
        for (int i = 0; i < st.N; i++)
        {
            if (i == 0 || st.S[i].Newbatch) b[k++] = new Batch { I0 = i };
            b[k - 1].I1 = i + 1;
        }
        return b;
    }

    private sealed class EncodeState
    {
        public readonly Rc C = Rc.StartEnc();
        public readonly DfModel M = new(), Trial = new();
        public readonly GifModel Gm = new();
        public Df? D;
        public readonly DfParsed P = new();
        public int Last;
    }

    /// <summary>Takes one stream apart and rebuilds it. Only if that gives the original bytes is it accepted (s.Ok) and
    /// coded.</summary>
    private static void EncodeStream(EncodeState x, ReadOnlySpan<byte> b, ref Found s)
    {
        ReadOnlySpan<byte> org = b.Slice((int)s.Org, (int)s.Orglen);
        if (s.Kind == K_JPEG)
        {
            Buf head = new(), o = new();
            Jpeg? j = Jpeg.Parse(org, out int used, head);
            if (j == null || used != org.Length) return;
            j.Write(head.Span, o);
            if (!o.Span.SequenceEqual(org)) return;
            j.Code(x.C);
            s.Ok = true;
            return;
        }
        Rc dry = Rc.StartDry();
        if (s.Kind == K_GIF)
        {
            GifParsed g = new();
            Buf o = new();
            if (!GifModel.Parse(org, s.N, g)) return;
            new GifModel().Code(dry, g.Px.AsSpan(0, g.N), g.Bits, g, o);
            if (!o.Span.SequenceEqual(org)) return;
            x.Gm.Code(x.C, g.Px.AsSpan(0, g.N), g.Bits, g, null);
            s.Raw = g.Px;
            s.Ok = true;
            return;
        }
        DfParsed P = x.P;
        Df d = x.D ??= new Df();
        byte[]? z = s.Kind == K_PNG ? PngGather(b[..(int)(s.Org + s.Orglen)], s.Org, out _, out _, out _) : null;
        ReadOnlySpan<byte> src = (z != null ? z.AsSpan(2) : org[(s.Kind == K_ZLIB ? 2 : 0)..])[..(int)s.Comp];
        if (!d.Parse(P, src, s.N)) return;
        s.Preset = (byte)d.Guess(P, s.Wbits, x.Last);
        fixed (byte* raw = P.Raw)
        {
            BitW w = new();
            x.Trial.CopyFrom(x.M);
            d.Code(x.Trial, dry, raw, P.N, s.Preset, s.Wbits, P, src, w);
            if (!w.Out.Span.SequenceEqual(src)) return;
            if (dry.Cost >> 19 >= (ulong)s.Comp * 12 / 100 + 4) return; /* exact, but too expensive to be worth it */
            x.Last = s.Preset;
            d.Code(x.M, x.C, raw, P.N, s.Preset, s.Wbits, P, src, null);
        }
        byte[]? u = s.Row != 0 ? PngUnfilter(P.Raw.AsSpan(0, P.N), (int)s.Row, (int)s.Bpp) : null;
        if (u == null)
        {
            s.Row = s.Bpp = 0;
            u = P.Raw;
            P.Raw = [];
        }
        s.Raw = u;
        s.Ok = true;
    }
    private static void EncodeBatch(byte[] data, int n, Streams st, Batch b)
    {
        EncodeState x = new();
        for (int i = b.I0; i < b.I1; i++)
        {
            ref Found s = ref st.S[i];
            if (s.Kind == K_BASE64) { s.Ok = true; continue; }  /* checked when it was found */
            try
            {
                EncodeStream(x, data.AsSpan(0, n), ref s);
            }
            catch (ScheatException e) when (e.ErrorCode != ScheatErrorCode.OutOfMemory)
            {
                /* failing is not an error: the stream simply stays as it is */
            }
        }
        x.C.Finish();
        b.Out = x.C.Out;
    }

    /// <summary>What the batches share while a layer is undone.</summary>
    private sealed class Rebuild(ArraySegment<byte> data, Streams st, byte[] side, ArraySegment<byte> dst, bool inPlace, long maxScratch)
    {
        public readonly ArraySegment<byte> Data = data; /* the layer's data */
        public readonly Streams St = st;
        public readonly byte[] Side = side;
        public readonly ArraySegment<byte> Dst = dst;
        public readonly bool InPlace = inPlace;         /* one thread: straight into Dst, no extra memory */
        public readonly long MaxScratch = maxScratch;
        public long At, Done;                           /* position in Data (InPlace only), bytes rebuilt so far */

        /// <summary>The unchanged data in front of a stream.</summary>
        public void CopyGap(long to)
        {
            long gap = to - At;
            if (gap > Dst.Count - Done) Env.Corrupt();
            Data.AsSpan((int)At, (int)gap).CopyTo(Dst.AsSpan((int)Done));
            Done += gap;
            At = to;
        }
    }

    private static void DecodeBatch(Rebuild J, Batch b)
    {
        Rc c = Rc.StartDec(J.Side, b.In, b.InN);
        DfModel m = new();
        GifModel gm = new();
        Df? d = null;
        long org = J.Dst.Count;
        for (int i = b.I0; i < b.I1; i++)
        {
            ref Found s = ref J.St.S[i];
            ReadOnlySpan<byte> t = J.Data.AsSpan((int)s.Off, (int)s.N);
            if (J.InPlace) J.CopyGap(s.Off);
            long done = Interlocked.Read(ref J.Done);
            if (done >= org || (s.Row != 0 && s.N > J.MaxScratch)) Env.Corrupt();
            /* the limits keep damaged data from using much more memory than the header promised */
            Buf o = J.InPlace ? new Buf(J.Dst[(int)done..]) : new Buf(org - done);
            if (s.Kind == K_BASE64)
            {
                long l = B64Len(s.N, s.A, s.P != 0);
                o.Need(l);
                B64Encode(t, s.A, s.P != 0, o.B.AsSpan(o.N, (int)l));
                o.N += (int)l;
            }
            else if (s.Kind == K_JPEG)
            {
                Jpeg j = Jpeg.FromHeader(t, s.A, s.P, J.MaxScratch);
                j.Code(c);
                j.Write(t, o);
            }
            else if (s.Kind == K_GIF) gm.Code(c, t, s.P, null, o);
            else
            {
                BitW w = new(o);
                ReadOnlySpan<byte> raw = s.Row != 0 && !t.IsEmpty ? PngRefilter(t, (int)s.Row, (int)s.Bpp) : t;
                if (s.Kind != K_DEFLATE) { w.Put(s.Cmf, 8); w.Put(s.Flg, 8); }
                d ??= new Df();
                fixed (byte* p = raw) d.Code(m, c, p, raw.Length, s.Preset, s.Wbits, null, default, w);
                if (s.Kind != K_DEFLATE) o.Be32(Adler32(raw));
                if (s.Kind == K_PNG)
                { /* split into IDAT chunks again */
                    o.Spread(o.Start, s.A, 8, 4);
                    for (Span<byte> z = o.B.AsSpan(o.Start, o.Count); !z.IsEmpty;)
                    {
                        int l = (int)Math.Min((uint)z.Length - 12, s.A);
                        BinaryPrimitives.WriteUInt32BigEndian(z, (uint)l);
                        "IDAT"u8.CopyTo(z[4..]);
                        BinaryPrimitives.WriteUInt32BigEndian(z[(l + 8)..], Crc32(z.Slice(4, l + 4)));
                        z = z[(l + 12)..];
                    }
                }
            }
            s.Orglen = o.Count;
            if (J.InPlace) { J.Done += o.Count; J.At += s.N; continue; }
            s.Raw = o.B.Length - o.N > o.N / 8 ? o.Span.ToArray() : o.B;
            if (Interlocked.Add(ref J.Done, o.N) > org) Env.Corrupt();
        }
    }

    // ---------- the plan: where the streams are and how to treat them ----------
    private static void CodePlan(Rc c, Streams st)
    {
        NumModel mGap = new(), mSize = new(), mChunk = new(), mRow = new(), mBpp = new(), mLine = new();
        Prob[] mKind = Prob.New(8), mWbits = Prob.New(8), mPreset = Prob.New(64), mCmf = Prob.New(256), mFlg = Prob.New(256), mP = Prob.New(16), mBatch = Prob.New(1);
        bool dec = c.Mode == Rc.DEC;
        uint n = c.Num(mSize, (uint)st.N);
        long prev = 0;
        for (uint i = 0; i < n; i++)
        {
            /* decoding: grow step by step, a damaged count must not allocate gigabytes */
            ref Found s = ref (dec ? ref st.Add() : ref st.S[i]);
            uint gap = c.Num(mGap, (uint)(s.Org - prev));
            if (dec) s.Org = gap;                   /* for now: distance from the previous stream */
            s.Kind = (byte)c.Tree(mKind, 3, s.Kind);
            if (s.Kind >= K_COUNT) Env.Corrupt();
            s.N = c.Num(mSize, (uint)s.N);
            s.Newbatch = c.Prob(ref mBatch[0], s.Newbatch);
            if (s.Kind <= K_PNG)
            {
                s.Preset = (byte)c.Tree(mPreset, 6, s.Preset);
                if (!Df.PresetOk(s.Preset)) Env.Corrupt();
                if (dec) s.Wbits = 15;              /* bare deflate streams always use the full window */
                if (s.Kind != K_DEFLATE)
                {
                    s.Wbits = (byte)(8 + c.Tree(mWbits, 3, dec ? 0 : Math.Max(s.Cmf >> 4, 1)));
                    s.Cmf = (byte)c.Tree(mCmf, 8, s.Cmf);
                    s.Flg = (byte)c.Tree(mFlg, 8, s.Flg);
                    s.Row = c.Num(mRow, s.Row);
                    if (s.Row != 0) s.Bpp = c.Num(mBpp, s.Bpp);
                    if (s.Wbits < 9 || (s.Row != 0 && (s.N % ((long)s.Row + 1) != 0 || s.Bpp == 0 || s.Bpp > 8))) Env.Corrupt();
                }
                if (s.Kind == K_PNG) { s.A = c.Num(mChunk, s.A); if (s.A == 0) Env.Corrupt(); }
            }
            else
            {
                s.P = (byte)c.Tree(mP, 4, s.P);
                if (s.Kind == K_JPEG) s.A = c.Num(mChunk, s.A);
                if (s.Kind == K_BASE64) { s.A = c.Num(mLine, s.A); if (s.A > 128) Env.Corrupt(); }
                if (s.Kind == K_GIF && (s.P < 2 || s.P > 8)) Env.Corrupt();
            }
            if (!dec) prev = s.Org + s.Orglen;
        }
    }

    /// <summary>The last line of defence: undo the whole layer and compare. Whatever goes wrong in here, the caller's
    /// data must survive.</summary>
    private static bool LayerIsExact(Env e, ReadOnlySpan<byte> b, Buf o, Buf side, long maxScratch)
    {
        try
        {
            byte[] t = GC.AllocateUninitializedArray<byte>(b.Length);
            Inverse(e, new ArraySegment<byte>(o.B, 0, o.N), side.B, 0, side.N, t, maxScratch);
            return b.SequenceEqual(t);
        }
        catch (ScheatException x) when (x.ErrorCode != ScheatErrorCode.OutOfMemory)
        {
            return false;
        }
    }

    /// <summary>False: nothing to do (o and side are then empty). Hints survive. maxScratch: most extra memory any stream
    /// needs to be rebuilt (raised here).</summary>
    public static bool Forward(Env e, byte[] b, int n, long maxOut, Buf o, Buf side, Hints h, ref Part[] fresh, ref long maxScratch)
    {
        Streams st = new();
        Scan(b.AsSpan(0, n), fresh, maxOut, st);
        if (st.N == 0) return false;
        long sum = 0;
        for (int i = 0; i < st.N; i++)
        {
            if (sum >= BATCH) { st.S[i].Newbatch = true; sum = 0; }
            sum += Work(st.S[i]);
        }
        Batch[] bat = MakeBatches(st);
        Pool.Parallel(e, bat.Length, k => EncodeBatch(b, n, st, bat[k]));
        /* drop the streams that did not work out */
        int kept = 0, kb = 0;
        foreach (Batch j in bat)
        {
            int before = kept;
            for (int i = j.I0; i < j.I1; i++)
            {
                Found s = st.S[i];
                if (!s.Ok) continue;
                s.Newbatch = kept != 0 && kept == before;
                if (s.Row != 0) s.Scratch = s.N;    /* for the filtered rows */
                maxScratch = Math.Max(maxScratch, s.Scratch);
                st.S[kept++] = s;
            }
            if (kept > before) bat[kb++] = j;
        }
        Array.Clear(st.S, kept, st.N - kept);
        st.N = kept;
        if (kept == 0) return false;

        Edit[] ed = new Edit[kept];
        for (int i = 0; i < kept; i++) ed[i] = new Edit(st.S[i].Org, st.S[i].Orglen, st.S[i].N);
        h.Remap(ed);
        long at = 0;
        fresh = new Part[kept];
        for (int i = 0; i < kept; i++)
        {
            ref Found s = ref st.S[i];
            o.Put(b.AsSpan((int)at, (int)(s.Org - at)));
            long start = o.N;
            o.Put(s.Raw.AsSpan(0, (int)s.N));
            fresh[i] = new Part(start, o.N);
            at = s.Org + s.Orglen;
            if (s.Row != 0) h.Pixels(start + s.N / ((long)s.Row + 1), o.N, s.Row, s.Bpp);
            else if (s.Hrow != 0) h.Pixels(start, o.N, s.Hrow, s.Hbpp);
            s.Raw = null;
        }
        o.Put(b.AsSpan((int)at, n - (int)at));
        h.Sort();

        Rc c = Rc.StartEnc();
        CodePlan(c, st);
        c.Finish();
        side.Varint((ulong)c.Out.N);
        side.Varint((ulong)kb);
        for (int i = 0; i < kb; i++) side.Varint((ulong)bat[i].Out.N);
        side.Put(c.Out.Span);
        for (int i = 0; i < kb; i++) side.Put(bat[i].Out.Span);
        if (!LayerIsExact(e, b.AsSpan(0, n), o, side, maxScratch))
        {
            o.N = side.N = h.N = 0;
            return false;
        }
        return true;
    }

    /// <summary>t: the transformed data; side[at, at + sn): the side information. Writes all of o. maxScratch: limit for the
    /// extra memory that a stream needs to be rebuilt.</summary>
    public static void Inverse(Env e, ArraySegment<byte> t, byte[] side, int at, int sn, ArraySegment<byte> o, long maxScratch)
    {
        Rd r = new(side, at, sn);
        Streams st = new();
        long n = t.Count, org = o.Count;
        ulong pl = r.Varint(), nb = r.Varint();
        if (nb > (ulong)sn || pl > (ulong)sn) Env.Corrupt();
        int[] len = new int[nb];
        for (int i = 0; i < len.Length; i++)
        {
            ulong l = r.Varint();
            if (l > (ulong)sn) Env.Corrupt();
            len[i] = (int)l;
        }
        CodePlan(Rc.StartDec(side, r.Bytes(pl), (int)pl), st);
        long p = 0;
        ulong jpegs = 0;
        for (int i = 0; i < st.N; i++)
        {
            ref Found s = ref st.S[i];
            if (s.Org > n - p || s.N > n - p - s.Org) Env.Corrupt();
            s.Off = p + s.Org;
            p = s.Off + s.N;
            /* a JPEG is not smaller than its headers; this also bounds the time they can take */
            if (s.Kind == K_JPEG && (s.A < s.N || (jpegs += s.A) > (ulong)org)) Env.Corrupt();
        }
        Batch[] bat = MakeBatches(st);
        if (bat.Length != len.Length) Env.Corrupt();
        for (int i = 0; i < bat.Length; i++)
        {
            bat[i].InN = len[i];
            bat[i].In = r.Bytes((ulong)len[i]);
        }
        if (r.Left != 0) Env.Corrupt();
        Rebuild J = new(t, st, side, o, e.Threads < 2 || bat.Length < 2, maxScratch);
        Pool.Parallel(e, bat.Length, k => DecodeBatch(J, bat[k]));
        if (!J.InPlace)
        { /* put the pieces together */
            J.Done = 0;
            for (int i = 0; i < st.N; i++)
            {
                ref Found s = ref st.S[i];
                J.CopyGap(s.Off);
                if (s.Orglen > org - J.Done) Env.Corrupt();
                s.Raw.AsSpan(0, (int)s.Orglen).CopyTo(o.AsSpan((int)J.Done));
                J.Done += s.Orglen;
                J.At += s.N;
                s.Raw = null;
            }
        }
        J.CopyGap(n);
        if (J.Done != org) Env.Corrupt();
    }
}
