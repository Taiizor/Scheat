// Deflate: decode a stream, predict its encoder, rebuild it bit for bit (deflate.c).
//
// A deflate stream is a list of decisions: "literal" or "copy n bytes from d bytes back". Different
// programs decide differently for the same data. We keep the uncompressed data, PREDICT the decisions
// by imitating zlib's match search, and store only where the prediction fails. Streams written by zlib
// cost almost nothing; other encoders cost a few percent.
// Copyright (c) 2026 Taiizor. MIT License.
using System;
using System.Runtime.CompilerServices;
using static Scheat.Common;

namespace Scheat;

internal struct DfBlock
{
    public int Type, Final;
    public uint Ntok, Stored;
    public long Hbit, Hlen;
}

/// <summary>A deflate stream taken apart.</summary>
internal sealed class DfParsed
{
    public byte[] Raw = [];
    public int N;                           /* bytes in Raw */
    public uint[] Tok = [];                 /* 0: literal, else length << 16 | distance */
    public int Nt;
    public DfBlock[] Blk = [];
    public int Nb;
    public long Used;                       /* bytes consumed */
}

/// <summary>Adaptive statistics, shared by a batch.</summary>
internal sealed class DfModel
{
    public const int HIT = 0;               /* [10][16] */
    public const int LIT = HIT + 10 * 16;   /* [3] */
    public const int SAME_DIST = LIT + 3;
    public const int LEN = SAME_DIST + 1;   /* [256] */
    public const int DIST_BITS = LEN + 256; /* [16] */
    public const int DIST_TOP = DIST_BITS + 16; /* [16] */
    public const int TYPE = DIST_TOP + 16;  /* [4][4] */
    public const int FIN = TYPE + 16, SAME_NT = FIN + 1, HDR = SAME_NT + 1;

    public readonly Prob[] P = Prob.New(HDR + 1);
    public readonly NumModel Nt = new(), Hlen = new();

    public void CopyFrom(DfModel m)
    {
        m.P.CopyTo(P, 0);
        Nt.CopyFrom(m.Nt);
        Hlen.CopyFrom(m.Hlen);
    }
}

/// <summary>Working state, reused between streams.</summary>
internal sealed unsafe class Df
{
    private static ReadOnlySpan<ushort> LBASE => [3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258];
    private static ReadOnlySpan<byte> LEXT => [0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0];
    private static ReadOnlySpan<ushort> DBASE => [1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577];
    private static ReadOnlySpan<byte> DEXT => [0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13];
    private static ReadOnlySpan<byte> BLORD => [16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15];

    private static int LenSym(uint l)
    {
        int i = 28;
        while (LBASE[i] > l) i--;
        return i;
    }
    private static int DistSym(uint d)
    {
        if (d < 5) return (int)d - 1;
        int n = Ilog2(d - 1);
        return n * 2 + (int)((d - 1) >> (n - 1) & 1);
    }

    // ---------- Huffman ----------
    private const int TBITS = 15;

    /// <summary>Decoding table: 15 bits of input -> symbol &lt;&lt; 4 | length. False for an invalid set of lengths.</summary>
    private static bool HuffTable(ushort[] t, ReadOnlySpan<byte> len)
    {
        Span<uint> cnt = stackalloc uint[16], next = stackalloc uint[16];
        cnt.Clear();
        uint code = 0, used = 0, total = 0;
        foreach (byte l in len) cnt[l]++;
        cnt[0] = 0;
        for (int b = 1; b < 16; b++)
        {
            code = (code + cnt[b - 1]) << 1;
            next[b] = code;
            used += cnt[b] << (15 - b);
            total += cnt[b];
        }
        if (used > 1u << 15) return false;
        if (used < 1u << 15 && !(total <= 1 && cnt[1] == total)) return false; /* incomplete: only a single code may be */
        Array.Clear(t);
        for (int i = 0; i < len.Length; i++)
        {
            int l = len[i];
            if (l == 0) continue;
            uint c = next[l]++, r = 0;
            for (int b = 0; b < l; b++) r |= (c >> b & 1) << (l - 1 - b);
            for (; r < 1u << TBITS; r += 1u << l) t[r] = (ushort)(i << 4 | l);
        }
        return true;
    }
    private static void HuffCodes(Span<ushort> o, ReadOnlySpan<byte> len)
    {
        Span<uint> cnt = stackalloc uint[16], next = stackalloc uint[16];
        cnt.Clear();
        uint code = 0;
        foreach (byte l in len) cnt[l]++;
        cnt[0] = 0;
        for (int b = 1; b < 16; b++) { code = (code + cnt[b - 1]) << 1; next[b] = code; }
        for (int i = 0; i < len.Length; i++)
        {
            int l = len[i];
            uint c = l != 0 ? next[l]++ : 0, r = 0;
            for (int b = 0; b < l; b++) r |= (c >> b & 1) << (l - 1 - b);
            o[i] = (ushort)r;
        }
    }
    private static void FixedLens(Span<byte> l, Span<byte> d)
    {
        for (int i = 0; i < 288; i++) l[i] = (byte)(i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8);
        d.Fill(5);
    }

    /// <summary>A heap of symbols by frequency, then depth.</summary>
    private static void Down(Span<int> heap, Span<uint> freq, Span<byte> depth, int n, int k)
    {
        int v = heap[k], j = k * 2;
        while (j <= n)
        {
            if (j < n && Smaller(freq, depth, heap[j + 1], heap[j])) j++;
            if (Smaller(freq, depth, v, heap[j])) break;
            heap[k] = heap[j];
            k = j;
            j *= 2;
        }
        heap[k] = v;
    }
    private static bool Smaller(Span<uint> freq, Span<byte> depth, int a, int b) => freq[a] < freq[b] || (freq[a] == freq[b] && depth[a] <= depth[b]);

    /// <summary>Builds code lengths exactly the way zlib does, ties included. Returns the largest used symbol.</summary>
    private static int ZlibTree(ReadOnlySpan<uint> freq0, int maxlen, Span<byte> len)
    {
        const int HS = 573;
        Span<uint> freq = stackalloc uint[HS];
        Span<int> heap = stackalloc int[HS + 1], dad = stackalloc int[HS], bl = stackalloc int[HS], cnt = stackalloc int[16];
        Span<byte> depth = stackalloc byte[HS];
        freq.Clear(); heap.Clear(); dad.Clear(); bl.Clear(); cnt.Clear(); depth.Clear();
        int elems = freq0.Length, n = 0, hm = HS, mc = -1, over = 0;
        freq0.CopyTo(freq);
        for (int i = 0; i < elems; i++) if (freq[i] != 0) heap[++n] = mc = i;
        while (n < 2) { int v = heap[++n] = mc < 2 ? ++mc : 0; freq[v] = 1; }
        for (int i = n / 2; i >= 1; i--) Down(heap, freq, depth, n, i);
        int node = elems;
        do
        {
            int a = heap[1];
            heap[1] = heap[n--];
            Down(heap, freq, depth, n, 1);
            int b = heap[1];
            heap[--hm] = a;
            heap[--hm] = b;
            freq[node] = freq[a] + freq[b];
            depth[node] = (byte)(Math.Max(depth[a], depth[b]) + 1);
            dad[a] = dad[b] = node;
            heap[1] = node++;
            Down(heap, freq, depth, n, 1);
        } while (n >= 2);
        heap[--hm] = heap[1];
        int h;
        for (h = hm + 1; h < HS; h++)
        {
            int v = heap[h], b = bl[dad[v]] + 1;
            if (b > maxlen) { b = maxlen; over++; }
            bl[v] = b;
            if (v <= mc) cnt[b]++;
        }
        if (over != 0)
        {
            do
            {
                int b = maxlen - 1;
                while (cnt[b] == 0) b--;
                cnt[b]--;
                cnt[b + 1] += 2;
                cnt[maxlen]--;
                over -= 2;
            } while (over > 0);
            for (int b = maxlen; b != 0; b--)
            {
                for (int k = cnt[b]; k != 0;)
                {
                    int v = heap[--h];
                    if (v <= mc) { bl[v] = b; k--; }
                }
            }
        }
        for (int i = 0; i < elems; i++) len[i] = (byte)bl[i];
        return mc;
    }

    /// <summary>Writes a dynamic block header the way zlib does. Returns its size in bits.</summary>
    private static long ZlibHeader(BitW w, ReadOnlySpan<byte> ll, int lm, ReadOnlySpan<byte> dl, int dm)
    {
        Span<byte> sym = stackalloc byte[640], ext = stackalloc byte[640], bl = stackalloc byte[19];
        Span<uint> f = stackalloc uint[19];
        f.Clear();
        int n = 0;
        for (int t = 0; t < 2; t++)
        {
            ReadOnlySpan<byte> a = t != 0 ? dl : ll;
            int mc = t != 0 ? dm : lm, prev = -1, next = a[0], cnt = 0, maxc = 7, minc = 4;
            if (next == 0) { maxc = 138; minc = 3; }
            for (int i = 0; i <= mc; i++)
            {
                int cur = next;
                next = i < mc ? a[i + 1] : 255;
                if (++cnt < maxc && cur == next) continue;
                if (cnt < minc) while (cnt-- != 0) { sym[n] = (byte)cur; ext[n++] = 0; }
                else if (cur != 0)
                {
                    if (cur != prev) { sym[n] = (byte)cur; ext[n++] = 0; cnt--; }
                    sym[n] = 16; ext[n++] = (byte)(cnt - 3);
                }
                else if (cnt <= 10) { sym[n] = 17; ext[n++] = (byte)(cnt - 3); }
                else { sym[n] = 18; ext[n++] = (byte)(cnt - 11); }
                cnt = 0;
                prev = cur;
                if (next == 0) { maxc = 138; minc = 3; }
                else if (cur == next) { maxc = 6; minc = 3; }
                else { maxc = 7; minc = 4; }
            }
        }
        for (int i = 0; i < n; i++) f[sym[i]]++;
        ZlibTree(f, 7, bl);
        int m = 18;
        while (m >= 3 && bl[BLORD[m]] == 0) m--;
        long total = 14 + 3 * (m + 1);
        for (int i = 0; i < n; i++) total += bl[sym[i]] + (sym[i] == 16 ? 2 : sym[i] == 17 ? 3 : sym[i] == 18 ? 7 : 0);
        Span<ushort> code = stackalloc ushort[19];
        HuffCodes(code, bl);
        w.Put((uint)(lm + 1 - 257), 5);
        w.Put((uint)dm, 5);
        w.Put((uint)(m + 1 - 4), 4);
        for (int i = 0; i <= m; i++) w.Put(bl[BLORD[i]], 3);
        for (int i = 0; i < n; i++)
        {
            w.Put(code[sym[i]], bl[sym[i]]);
            if (sym[i] >= 16) w.Put(ext[i], sym[i] == 16 ? 2 : sym[i] == 17 ? 3 : 7);
        }
        return total;
    }

    // ---------- decoding ----------
    private readonly ushort[] _hdrT = new ushort[1 << TBITS], _litT = new ushort[1 << TBITS], _distT = new ushort[1 << TBITS];
    /* for the fixed code, built once: random data often asks for it */
    private ushort[]? _fixLitT, _fixDistT;

    /// <summary>Makes room for <paramref name="want"/> more elements behind the first n.</summary>
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static void GROW<T>(ref T[] p, long n, long want)
    {
        if (n + want > p.Length) Regrow(ref p, n, want);
    }
    [MethodImpl(MethodImplOptions.NoInlining)]
    private static void Regrow<T>(ref T[] p, long n, long want)
    {
        if (n + want > Array.MaxLength) Env.Fail(ScheatErrorCode.OutOfMemory);
        T[] q = GC.AllocateUninitializedArray<T>((int)Math.Min((p.Length + want) * 2, Array.MaxLength));
        p.AsSpan(0, (int)n).CopyTo(q);
        p = q;
    }

    private bool ReadHeader(ref BitR r, scoped Span<byte> ll, scoped Span<byte> dl)
    {
        ushort[] t = _hdrT;
        int hl = (int)r.Get(5) + 257, hd = (int)r.Get(5) + 1, hc = (int)r.Get(4) + 4;
        Span<byte> bl = stackalloc byte[19], all = stackalloc byte[320];
        bl.Clear();
        all.Clear();
        if (hl > 286 || hd > 30) return false;
        for (int i = 0; i < hc; i++) bl[BLORD[i]] = (byte)r.Get(3);
        if (r.Bad || !HuffTable(t, bl)) return false;
        for (int i = 0; i < hl + hd;)
        {
            uint x = t[r.Peek(TBITS)];
            if (x == 0) return false;
            r.Pos += x & 15;
            int s = (int)(x >> 4), v = 0, c = 1;
            if (s < 16) v = s;
            else if (s == 16) { if (i == 0) return false; v = all[i - 1]; c = 3 + (int)r.Get(2); }
            else c = s == 17 ? 3 + (int)r.Get(3) : 11 + (int)r.Get(7);
            if (r.Bad || i + c > hl + hd) return false;
            while (c-- != 0) all[i++] = (byte)v;
        }
        ll.Clear();
        dl.Clear();
        all[..hl].CopyTo(ll);
        all.Slice(hl, hd).CopyTo(dl);
        return ll[256] != 0;
    }

    /// <summary>Decodes the raw deflate stream at the start of b. False if it is not a valid one.</summary>
    public bool Parse(DfParsed P, ReadOnlySpan<byte> b, long maxRaw)
    {
        BitR r = new(b);
        long bits = b.Length * 8L;
        Span<byte> ll = stackalloc byte[288], dl = stackalloc byte[32];
        P.N = P.Nt = P.Nb = 0;
        for (bool fin = false; !fin;)
        {
            DfBlock k = default;
            k.Final = (int)r.Get(1);
            fin = k.Final != 0;
            k.Type = (int)r.Get(2);
            if (r.Bad || k.Type == 3) return false;
            if (k.Type == 0)
            {
                uint pad = r.Peek((int)(-r.Pos & 7));
                r.Pos = (r.Pos + 7) & ~7L;
                uint l = r.Get(16), c = r.Get(16);
                long i = r.Pos >> 3;
                if (r.Bad || pad != 0 || (l ^ c) != 0xffff || l > b.Length - i || l > maxRaw - P.N) return false;
                GROW(ref P.Raw, P.N, l + 1L);
                b.Slice((int)i, (int)l).CopyTo(P.Raw.AsSpan(P.N));
                P.N += (int)l;
                r.Pos += (long)l * 8;
                k.Stored = l;
            }
            else
            {
                k.Hbit = r.Pos;
                ushort[] litT = _litT, distT = _distT;
                if (k.Type == 1)
                {
                    if (_fixLitT == null || _fixDistT == null)
                    {
                        FixedLens(ll, dl);
                        HuffTable(_fixLitT = new ushort[1 << TBITS], ll);
                        HuffTable(_fixDistT = new ushort[1 << TBITS], dl);
                    }
                    (litT, distT) = (_fixLitT, _fixDistT);
                }
                else if (!ReadHeader(ref r, ll, dl) || !HuffTable(litT, ll) || !HuffTable(distT, dl)) return false;
                k.Hlen = r.Pos - k.Hbit;
                if (!Tokens(P, ref r, litT, distT, bits, maxRaw, ref k.Ntok) || r.Bad || r.Pos > bits) return false;
            }
            GROW(ref P.Blk, P.Nb, 1);
            P.Blk[P.Nb++] = k;
        }
        if (r.Peek((int)(-r.Pos & 7)) != 0) return false; /* padding must be zero */
        P.Used = (r.Pos + 7) >> 3;
        return true;
    }
    private static bool Tokens(DfParsed P, ref BitR r, ushort[] litT, ushort[] distT, long bits, long maxRaw, ref uint ntok)
    {
        for (; ; )
        {
            uint x = litT[r.Peek(TBITS)];
            if (x == 0) return false;
            r.Pos += x & 15;
            uint s = x >> 4;
            if (s == 256) return true;
            if (r.Pos > bits || s > 285) return false;
            GROW(ref P.Tok, P.Nt, 1);
            GROW(ref P.Raw, P.N, 260);
            if (s < 256) { P.Raw[P.N++] = (byte)s; P.Tok[P.Nt++] = 0; }
            else
            {
                uint l = LBASE[(int)s - 257] + r.Get(LEXT[(int)s - 257]);
                x = distT[r.Peek(TBITS)];
                if (x == 0 || x >> 4 > 29) return false;
                r.Pos += x & 15;
                uint dd = DBASE[(int)(x >> 4)] + r.Get(DEXT[(int)(x >> 4)]);
                if (dd > (uint)P.N || r.Bad) return false;
                byte[] raw = P.Raw;
                int n = P.N;
                if (dd >= l) raw.AsSpan(n - (int)dd, (int)l).CopyTo(raw.AsSpan(n));
                else for (int i = 0; i < (int)l; i++) raw[n + i] = raw[n + i - (int)dd];
                P.N = n + (int)l;
                P.Tok[P.Nt++] = l << 16 | dd;
            }
            ntok++;
            if (P.N > maxRaw) return false;
        }
    }

    // ---------- predicting the decisions ----------
    /* zlib's levels with both memory settings, its filtered / RLE / Huffman-only
     * strategies, and a few generic searches for other encoders.
     * Columns: good, lazy, nice, chain (zlib's configuration table); lazy matching;
     * memLevel; Z_FILTERED; 1: Z_RLE, 2: Z_HUFFMAN_ONLY. The index is part of the format. */
    private static readonly short[][] PRESET = [
        [8, 16, 128, 128, 1, 8, 0, 0], [32, 258, 258, 4096, 1, 8, 0, 0], [4, 4, 8, 4, 0, 8, 0, 0], [8, 16, 32, 32, 1, 8, 0, 0],
        [4, 5, 16, 8, 0, 8, 0, 0], [4, 6, 32, 32, 0, 8, 0, 0], [4, 4, 16, 16, 1, 8, 0, 0], [8, 32, 128, 256, 1, 8, 0, 0],
        [32, 128, 258, 1024, 1, 8, 0, 0], [8, 16, 128, 128, 1, 9, 0, 0], [32, 258, 258, 4096, 1, 9, 0, 0], [4, 4, 8, 4, 0, 9, 0, 0],
        [8, 16, 32, 32, 1, 9, 0, 0], [4, 5, 16, 8, 0, 9, 0, 0], [4, 6, 32, 32, 0, 9, 0, 0], [4, 4, 16, 16, 1, 9, 0, 0],
        [8, 32, 128, 256, 1, 9, 0, 0], [32, 128, 258, 1024, 1, 9, 0, 0], [8, 16, 128, 128, 1, 8, 1, 0], [32, 258, 258, 4096, 1, 8, 1, 0],
        [8, 16, 32, 32, 1, 8, 1, 0], [4, 4, 16, 16, 1, 8, 1, 0], [8, 32, 128, 256, 1, 8, 1, 0], [32, 128, 258, 1024, 1, 8, 1, 0],
        [8, 16, 128, 128, 1, 9, 1, 0], [32, 258, 258, 4096, 1, 9, 1, 0], [8, 16, 32, 32, 1, 9, 1, 0], [4, 4, 16, 16, 1, 9, 1, 0],
        [8, 32, 128, 256, 1, 9, 1, 0], [32, 128, 258, 1024, 1, 9, 1, 0], [0, 0, 0, 0, 0, 8, 0, 1], [0, 0, 0, 0, 0, 8, 0, 2],
        [258, 258, 258, 4096, 0, 9, 0, 0], [258, 258, 258, 4096, 1, 9, 0, 0], [4, 258, 258, 16, 1, 9, 0, 0], [4, 258, 258, 64, 1, 9, 0, 0],
    ];
    public static bool PresetOk(int preset) => preset >= 0 && preset < PRESET.Length;

    /* zlib's hash chains. Positions are offset by `_base`, so that entries of
     * earlier streams expire without clearing the tables. */
    private readonly Block _chains = new((65536 + 32768) * sizeof(uint));
    private byte* _s;                       /* only valid during Code and Guess */
    private long _n, _ins, _cpos;           /* _cpos: position of the match found in advance */
    private uint _base, _maxd, _ctok, _mask;
    private int _shift, _good, _lazy, _nice, _chain, _rle;
    private bool _slow, _filt;
    private uint[] _tok = [];

    private void PredStart(byte* s, long n, int preset, int wbits)
    {
        if (_base > 3000000000u || _base == 0) { new Span<uint>(_chains.P, 65536).Clear(); _base = 1; }
        _s = s;
        _n = n;
        _ins = 0;
        _cpos = -1;
        _maxd = (1u << wbits) - 262;
        short[] p = PRESET[preset];
        _good = p[0]; _lazy = p[1]; _nice = p[2]; _chain = p[3];
        _slow = p[4] != 0; _filt = p[6] != 0; _rle = p[7];
        _shift = p[5] == 9 ? 6 : 5;
        _mask = p[5] == 9 ? 65535u : 32767u;
    }
    private void PredEnd() => _base += (uint)_n + 1;

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private uint PredHash(byte* p) => ((uint)p[0] << (2 * _shift) ^ (uint)p[1] << _shift ^ p[2]) & _mask;

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private void PredInsert(long to)
    {
        if (_ins < to) PredInsert2(to);
    }
    private void PredInsert2(long to)
    {
        uint* head = (uint*)_chains.P, prev = head + 65536;
        long i = _ins, end = Math.Min(to, _n - 2);
        for (; i < end; i++)
        {
            uint h = PredHash(_s + i);
            prev[i & 32767] = head[h];
            head[h] = _base + (uint)i;
        }
        _ins = to;
    }
    /// <summary>Longest match at i if longer than best, else 0 (mirrors zlib's longest_match).</summary>
    private uint PredSearch(long i, int best)
    {
        long look = _n - i;
        if (look < 3) return 0;
        uint* head = (uint*)_chains.P, prev = head + 65536;
        byte* s = _s + i;
        int maxl = look < 258 ? (int)look : 258, nice = _nice < maxl ? _nice : maxl;
        int chain = best >= _good ? _chain >> 2 : _chain;
        /* the first candidate may be maxd away, later ones must be closer; position 0 is never matched */
        uint bas = _base, here = bas + (uint)i, lim = i > _maxd ? here - _maxd : bas;
        uint c = head[PredHash(s)], bd = 0;
        if (best >= maxl || c <= bas || here - c > _maxd) return 0;
        for (; ; )
        {
            /* bas < c, and c is at most _maxd before here: the match starts inside the data */
            byte* m = s - (here - c);
            if (m[best] == s[best] && m[0] == s[0])
            {
                int l = MatchLen(m, s, maxl);
                if (l > best) { best = l; bd = here - c; if (l >= nice) break; }
            }
            uint nx = prev[(c - bas) & 32767];
            if (nx <= lim || nx >= c || --chain <= 0) break;
            c = nx;
        }
        if (bd == 0) return 0;
        if (_slow && best <= 5 && (_filt || (best == 3 && bd > 4096))) return 0;
        return (uint)best << 16 | bd;
    }
    private uint PredNext(long i)
    {
        if (_rle != 0)
        {
            if (_rle == 2 || i == 0) return 0;
            uint l0 = 0;
            while (l0 < 258 && i + l0 < _n && _s[i + l0] == _s[i - 1]) l0++;
            return l0 >= 3 ? l0 << 16 | 1 : 0;
        }
        PredInsert(i);
        uint t = _cpos == i ? _ctok : PredSearch(i, 2);
        if (!_slow || t == 0) return t;
        int l = (int)(t >> 16);
        if (l >= _lazy) return t;
        PredInsert(i + 1);
        uint t2 = i + 1 < _n ? PredSearch(i + 1, l) : 0;
        if (t2 == 0) return t;
        _cpos = i + 1;
        _ctok = t2;
        return 0;
    }
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private void PredTake(long i, uint tok)
    { /* fast levels do not index the inside of long matches */
        int l = tok != 0 ? (int)(tok >> 16) : 1;
        if (!_slow && _rle == 0 && l > _lazy) { PredInsert(i + 1); _ins = i + l; }
    }

    /// <summary>Which encoder settings predict the first tokens best?</summary>
    public int Guess(DfParsed P, int wbits, int first)
    {
        int best = first;
        long bm = long.MaxValue, lim = Math.Min(P.Nt, 4000);
        fixed (byte* raw = P.Raw)
        {
            for (int k = -1; k < PRESET.Length; k++)
            {
                int preset = k < 0 ? first : k;
                if (k == first) continue;
                long i = 0, bad = 0;
                int ti = 0;
                PredStart(raw, P.N, preset, wbits);
                for (int b = 0; b < P.Nb && ti < lim && bad < bm; b++)
                {
                    i += P.Blk[b].Stored;
                    for (uint j = 0; j < P.Blk[b].Ntok && ti < lim && bad < bm; j++)
                    {
                        uint t = P.Tok[ti++];
                        if (PredNext(i) != t) bad++;
                        PredTake(i, t);
                        i += t != 0 ? t >> 16 : 1;
                    }
                }
                PredEnd();
                if (bad < bm) { bm = bad; best = preset; }
                if (bm == 0) break;
            }
        }
        GC.KeepAlive(this);
        return best;
    }

    // ---------- coding the decisions ----------
    /// <summary>Encodes (P and src given) or decodes (P = null) the decisions for raw[0, n).
    /// If w is given, the deflate stream itself is written to it.</summary>
    [SkipLocalsInit]
    public void Code(DfModel m, Rc c, byte* raw, long n, int preset, int wbits, DfParsed? P, ReadOnlySpan<byte> src, BitW? w)
    {
        Prob[] mp = m.P;
        Span<Prob> mLen = mp.AsSpan(DfModel.LEN, 256), mDistBits = mp.AsSpan(DfModel.DIST_BITS, 16);
        long i = 0;
        int bi = 0, ti = 0, lastType = 3, fin = 0;
        uint lastNt = 16383, hist = 0;
        Span<uint> lf = stackalloc uint[286], df = stackalloc uint[30];
        Span<byte> ll = stackalloc byte[288], dl = stackalloc byte[32];
        Span<ushort> lc = stackalloc ushort[288], dc = stackalloc ushort[32];
        PredStart(raw, n, preset, wbits);
        while (fin == 0)
        {
            DfBlock B = P != null ? P.Blk[bi++] : default;
            fin = c.Prob(ref mp[DfModel.FIN], B.Final);
            int type = c.Prob(ref mp[DfModel.TYPE + lastType * 4], B.Type >> 1) * 2;
            type |= c.Prob(ref mp[DfModel.TYPE + lastType * 4 + 1 + (type >> 1)], B.Type & 1);
            if (type == 3) Env.Corrupt();
            lastType = type;
            if (w != null) { w.Put((uint)fin, 1); w.Put((uint)type, 2); }
            if (type == 0)
            {
                uint l = c.Bits(16, B.Stored);
                if (l > n - i) Env.Corrupt();
                if (w != null)
                {
                    w.Align();
                    w.Put(l, 16);
                    w.Put(l ^ 0xffff, 16);
                    w.Out.Put(new ReadOnlySpan<byte>(raw + i, (int)l));
                }
                i += l;
                if (fin != 0 && i != n) Env.Corrupt();
                continue;
            }
            uint nt = 0, want = 0;
            lf.Clear();
            df.Clear();
            lf[256] = 1;
            if (fin == 0)
            {
                bool same = c.Prob(ref mp[DfModel.SAME_NT], B.Ntok == lastNt);
                want = same ? lastNt : c.Num(m.Nt, B.Ntok);
                lastNt = want;
            }
            while (fin != 0 ? i < n : nt < want)
            {
                if (i >= n) Env.Corrupt();
                uint g = PredNext(i), gl = g >> 16, t = P != null ? P.Tok[ti++] : 0;
                int k = g == 0 ? 0 : gl < 8 ? (int)gl - 2 : gl < 16 ? 6 : gl < 32 ? 7 : gl < 258 ? 8 : 9;
                bool ok = c.Prob(ref mp[DfModel.HIT + k * 16 + (int)(hist & 15)], t == g);
                hist = hist * 2 + (ok ? 0u : 1u);
                if (ok) t = g;
                else if (g != 0 && c.Prob(ref mp[DfModel.LIT + (gl < 5 ? 0 : gl < 16 ? 1 : 2)], t == 0)) t = 0;
                else
                {
                    uint l = 3 + (uint)c.Tree(mLen, 8, P != null ? (int)(t >> 16) - 3 : 0), dd;
                    if (g != 0 && c.Prob(ref mp[DfModel.SAME_DIST], (t & 65535) == (g & 65535))) dd = g & 65535;
                    else
                    {
                        uint v = P != null ? (t & 65535) - 1 : 0;
                        int nb = v != 0 ? Ilog2(v) + 1 : 0;
                        nb = c.Tree(mDistBits, 4, nb);
                        dd = nb > 0 ? 1u : 0u;
                        if (nb > 1) dd = dd * 2 + (uint)c.Prob(ref mp[DfModel.DIST_TOP + nb], (int)(v >> (nb - 2) & 1));
                        if (nb > 2) dd = dd << (nb - 2) | c.Bits(nb - 2, v & ((1u << (nb - 2)) - 1));
                        dd++;
                    }
                    if (l > n - i || dd > i || dd > 32768) Env.Corrupt();
                    t = l << 16 | dd;
                    if (P == null) for (uint x = 0; x < l; x++) if (raw[i + x] != raw[i + x - dd]) Env.Corrupt();
                }
                PredTake(i, t);
                GROW(ref _tok, nt, 1);
                _tok[nt++] = t;
                if (t != 0) { lf[257 + LenSym(t >> 16)]++; df[DistSym(t & 65535)]++; i += t >> 16; }
                else lf[raw[i++]]++;
            }
            /* Huffman codes: would zlib have built them like this? If not, keep the header bits. */
            ll.Clear();
            dl.Clear();
            if (type == 2)
            {
                BitW h = new();
                int lm = ZlibTree(lf, 15, ll), dm = ZlibTree(df, 15, dl);
                long hl = ZlibHeader(h, ll, lm, dl, dm);
                h.Align();
                BitR a = new(P != null ? src[..(int)((B.Hbit + B.Hlen + 7) >> 3)] : default) { Pos = B.Hbit };
                bool same = false;
                if (P != null && B.Hlen == hl)
                {
                    BitR z = new(h.Out.Span);
                    same = true;
                    for (long k = 0; k < hl && same; k++) same = a.Get(1) == z.Get(1);
                    a.Pos = B.Hbit;
                }
                if (!c.Prob(ref mp[DfModel.HDR], same))
                {
                    hl = c.Num(m.Hlen, (uint)B.Hlen);
                    if (hl > 5000) Env.Corrupt();
                    h = new BitW();
                    for (long k = 0; k < hl; k++) h.Put(c.Bits(1, P != null ? a.Get(1) : 0), 1);
                    h.Align();
                    BitR z = new(h.Out.Span);
                    if (hl == 0 || !ReadHeader(ref z, ll, dl) || z.Pos != hl) Env.Corrupt();
                }
                if (w != null) { BitR z = new(h.Out.Span); for (long k = 0; k < hl; k++) w.Put(z.Get(1), 1); }
            }
            else FixedLens(ll, dl);
            if (w != null)
            {
                HuffCodes(lc, ll);
                HuffCodes(dc, dl);
                long p = i;
                for (uint k = 0; k < nt; k++) p -= _tok[k] != 0 ? _tok[k] >> 16 : 1;
                for (uint k = 0; k < nt; k++)
                {
                    uint t = _tok[k];
                    if (t == 0) { int v = raw[p++]; w.Put(lc[v], ll[v]); continue; }
                    uint l = t >> 16, d = t & 65535;
                    int s = LenSym(l), ds = DistSym(d);
                    w.Put(lc[257 + s], ll[257 + s]);
                    w.Put(l - LBASE[s], LEXT[s]);
                    w.Put(dc[ds], dl[ds]);
                    w.Put(d - DBASE[ds], DEXT[ds]);
                    p += l;
                }
                w.Put(lc[256], ll[256]);
            }
        }
        w?.Align();
        PredEnd();
        GC.KeepAlive(this);
    }
}
