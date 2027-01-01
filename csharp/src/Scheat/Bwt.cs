// Burrows-Wheeler transform: suffix sorting by induction (Nong, Zhang, Chan), a model for the result, and
// the way back, from eight places at once (bwt.c).
// Copyright (c) 2026 Taiizor. MIT License.
using System;
using System.Runtime.CompilerServices;
using static Scheat.Common;

namespace Scheat;

/// <summary>For prose, databases and the like, where it needs a tenth of the time of context mixing for about the same
/// size. A block is sorted as a whole, and its result is coded in independent sections.</summary>
internal static unsafe class Bwt
{
    public const int BLOCK = 2048;                      /* segments: 64 MB */
    public const int SECTION = 128;                     /* 4 MB */
    public const int ROWS = 8;                          /* places where undoing it starts */
    private const int STEP = 4096;                      /* divides a segment and a part */

    /// <summary>What decoding a block of n bytes needs: the rows, or a section and its model.</summary>
    public static long Memory(long n) => 4 * n + 130L * SEG;
    private static int PartSize(int n) => n / (ROWS * STEP) * STEP;

    // ---------- suffix array ----------
    /* The text of the first level are bytes, later numbers: the names of substrings */
    private interface IText { int At(int i); }
    private readonly struct Bytes(byte* p) : IText
    {
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public int At(int i) => p[i];
    }
    private readonly struct Names(int* p) : IText
    {
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public int At(int i) => p[i];
    }

    /// <summary>Where the suffixes with a certain first character end or begin.</summary>
    private static void Buckets<T>(T s, int n, int* to, int names, bool ends) where T : struct, IText
    {
        new Span<int>(to, names).Clear();
        for (int i = 0; i < n; i++) to[s.At(i)]++;
        for (int i = 0, sum = 0; i < names; i++) { int k = to[i]; sum += k; to[i] = ends ? sum : sum - k; }
    }
    /// <summary>Sorts all suffixes, given the order of those that start a run of smaller ones. The suffix before another one
    /// is larger than that if its first character is, or if both are equal and the other one is larger than its own
    /// next.</summary>
    private static void Induce<T>(T s, int n, int* sa, int* to, int names) where T : struct, IText
    {
        Buckets(s, n, to, names, false);
        sa[to[s.At(n - 1)]++] = n - 1;                  /* before all others: nothing follows */
        for (int i = 0; i < n; i++)
        {
            int j = sa[i] - 1;
            if (j < 0) continue;
            int c = s.At(j);
            if (c >= s.At(j + 1)) sa[to[c]++] = j;
        }
        Buckets(s, n, to, names, true);
        for (int i = n; i-- > 0;)
        {
            int j = sa[i] - 1;
            if (j < 0) continue;
            int c = s.At(j), next = s.At(j + 1);
            if (c < next || (c == next && i >= to[c])) sa[--to[c]] = j;
        }
    }
    private static bool Starts(bool* small, int i) => i > 0 && small[i] && !small[i - 1]; /* a smaller suffix after a larger one */
    private static bool SamePart<T>(T s, int n, bool* small, int a, int b) where T : struct, IText
    { /* from one start to the next */
        for (int d = 0; ; d++)
        {
            if (a + d >= n || b + d >= n || s.At(a + d) != s.At(b + d) || small[a + d] != small[b + d]) return false;
            if (d != 0 && (Starts(small, a + d) || Starts(small, b + d))) return Starts(small, a + d) && Starts(small, b + d);
        }
    }
    private static void SortSuffixes<T>(T s, int* sa, int n, int names) where T : struct, IText
    {
        if (n == 1) { sa[0] = 0; return; }
        fixed (bool* small = new bool[n])               /* is the suffix smaller than the next one? */
        fixed (int* to = new int[names])
        {
            for (int i = n - 1; i-- > 0;) small[i] = s.At(i) < s.At(i + 1) || (s.At(i) == s.At(i + 1) && small[i + 1]);
            /* 1. sort the parts between two starts */
            Buckets(s, n, to, names, true);
            new Span<int>(sa, n).Fill(-1);
            for (int i = 1; i < n; i++) if (Starts(small, i)) sa[--to[s.At(i)]] = i;
            Induce(s, n, sa, to, names);
            /* 2. number them; equal parts get the same number */
            int m = 0, count = 0;
            for (int i = 0; i < n; i++) if (Starts(small, sa[i])) sa[m++] = sa[i];
            new Span<int>(sa + m, n - m).Fill(-1);
            for (int i = 0; i < m; i++)
            {
                if (i == 0 || !SamePart(s, n, small, sa[i - 1], sa[i])) count++;
                sa[m + sa[i] / 2] = count - 1;          /* two starts are never next to each other */
            }
            int* part = sa + n - m;
            for (int i = n, k = n; i-- > m;) if (sa[i] >= 0) sa[--k] = sa[i];
            /* 3. the order of the starts, and with it that of everything */
            if (count < m) SortSuffixes(new Names(part), sa, m, count);
            else for (int i = 0; i < m; i++) sa[part[i]] = i;
            for (int i = 1, k = 0; i < n; i++) if (Starts(small, i)) part[k++] = i;
            for (int i = 0; i < m; i++) sa[i] = part[sa[i]];
            new Span<int>(sa + m, n - m).Fill(-1);
            Buckets(s, n, to, names, true);
            for (int i = m; i-- > 0;) { int j = sa[i]; sa[i] = -1; sa[--to[s.At(j)]] = j; }
            Induce(s, n, sa, to, names);
        }
    }

    // ---------- the model for the transformed text ----------
    /* Most bytes repeat the last one. After three in a row, one decision says whether that goes on; otherwise, the bits
     * of the byte are predicted by what came recently (order 0, learning fast), and by what follows the last byte and the
     * last different one. A table corrects the result. */
    private const int RUN = 3;
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static void Learn(ref ushort p, int y, int rate) => p = (ushort)(p + ((y - p) >> rate));
    private static uint Within(uint p) => Math.Min(Math.Max(p, 16), 65519);

    /// <summary>Codes a section of a transformed block, with a model of its own.</summary>
    public static void Code(Rc c, byte* s, int n)
    {
        ushort[] model = new ushort[256 + 65536 + 4 * 2 * 256 * 17 + 32 + 10 * 256];
        fixed (ushort* recent = model)
        {
            /* fix: by run length, and whether the last byte is still possible */
            ushort* after = recent + 256, fix = after + 65536, runByLength = fix + 4 * 2 * 256 * 17, runByByte = runByLength + 32;
            model.AsSpan(0, 256 + 65536).Fill(32768);
            for (int i = 0; i < 4 * 2 * 256; i++) for (int k = 0; k < 17; k++) fix[i * 17 + k] = (ushort)Math.Min(k << 12, 65535);
            new Span<ushort>(runByLength, 32 + 10 * 256).Fill(50000);
            ushort runs = 50000;
            bool dec = c.Mode == Rc.DEC;
            uint last = 0, other = 0;                   /* the last byte, the one before the run, */
            int run = 0;                                /* its length */
            for (int i = 0; i < n; i++)
            {
                uint v = dec ? 0u : s[i];
                if (run >= RUN)
                {
                    int k = run < 16 ? run : run < 32 ? 16 + (run - 16) / 4 : run < 255 ? 20 + run / 32 : 28;
                    ref ushort a = ref runByLength[k], b = ref runByByte[(run < 8 ? run : run < 32 ? 8 : 9) * 256 + (int)last];
                    int yes = c.Bit(Within((5u * a + 6u * b + 5u * runs) >> 4), v == last ? 1 : 0), y = -yes & 65535;
                    Learn(ref a, y, 7);
                    Learn(ref b, y, 5);
                    Learn(ref runs, y, 4);
                    if (yes != 0)
                    {
                        if (dec) s[i] = (byte)last;
                        run++;
                        continue;
                    }
                }
                ushort* p1 = after + last * 256, p2 = after + other * 256, f0 = fix + Math.Min(run, RUN) * 2 * 256 * 17;
                uint r = 1, expect = last | 256, possible = 1;
                for (int b = 7; b >= 0; b--)
                {
                    uint p = (7u * recent[r] + 7u * p1[r] + 2u * p2[r]) >> 4;
                    ushort* f = f0 + (possible * 256 + r) * 17 + (p >> 12);
                    int q = f[0] + (((f[1] - f[0]) * (int)(p & 4095)) >> 12);
                    int bit = c.Bit(Within((3u * (uint)q + p) >> 2), (int)(v >> b) & 1), y = -bit & 65535;
                    Learn(ref recent[r], y, 2);
                    Learn(ref p1[r], y, 4);
                    Learn(ref f[0], y, 6);
                    Learn(ref f[1], y, 6);
                    r = r * 2 + (uint)bit;
                    possible = r == expect >> b ? 1u : 0u;
                }
                r &= 255;
                if (dec) s[i] = (byte)r;
                if (r == last) run++;
                else { other = last; last = r; run = 0; }
            }
        }
    }

    // ---------- blocks ----------
    /// <summary>Transforms s; the result has the same size. Rows of the sorted matrix: 0 is the empty suffix. The last
    /// column has no byte in the row of the whole text, so the result leaves that row out. rows[k] is the one of the suffix
    /// at k * PartSize(n): where the decoder starts.</summary>
    public static byte[] Sort(byte[] text, int n, uint[] rows)
    {
        int part = PartSize(n);
        byte[] result = GC.AllocateUninitializedArray<byte>(n);
        fixed (byte* s = text, to = result)
        fixed (int* sa = GC.AllocateUninitializedArray<int>(n))
        {
            SortSuffixes(new Bytes(s), sa, n, 256);
            byte* t = to;
            *t++ = s[n - 1];
            for (int i = 0; i < n; i++)
            {
                int at = sa[i];
                if (at != 0) *t++ = s[at - 1];
                if ((at & (STEP - 1)) != 0) continue;
                for (int k = 0; k < ROWS; k++) if (at == k * part) rows[k] = (uint)i + 1;
            }
        }
        return result;
    }

    /// <summary>Undoes the sorting of the segments seg of data, which hold n bytes, in place.</summary>
    public static void Restore(Env e, ArraySegment<byte> data, int[] list, int i0, int cnt, int n, uint[] rows)
    {
        foreach (uint r in rows) if (r < 1 || r > (uint)n) Env.Corrupt();
        uint[] next = new uint[n + 1], starts = new uint[257], to = new uint[256];  /* starts: the rows that begin with a byte */
        for (int i = 0; i < cnt; i++) foreach (byte b in Place(i)) starts[b + 1]++;
        starts[0] = 1;
        for (int b = 0; b < 256; b++) { to[b] = starts[b]; starts[b + 1] += starts[b]; }
        /* next: the row of the suffix without its first byte. All entries stay within 0..n, whatever the data */
        uint row = 0;
        for (int i = 0; i < cnt; i++)
        {
            foreach (byte b in Place(i))
            {
                if (row == rows[0]) row++;
                next[to[b]++] = row++;
            }
        }
        int shift = 0;
        while (n >> shift > 65535) shift++;
        byte[] hints = new byte[(n >> shift) + 1];      /* the byte that the first of some rows begins with */
        for (int i = 0, b = 0; i < hints.Length; i++) { while ((uint)(i << shift) >= starts[b + 1]) b++; hints[i] = (byte)b; }
        /* each thread does some of the parts, all of them at once */
        int part = PartSize(n), tasks = e.Threads >= 8 ? 8 : e.Threads >= 4 ? 4 : e.Threads >= 2 ? 2 : 1;
        Pool.Parallel(e, tasks, task =>
        {
            int count = ROWS / tasks, k0 = task * count;
            uint* at = stackalloc uint[ROWS];
            byte** put = stackalloc byte*[ROWS];
            for (int k = 0; k < count; k++) at[k] = rows[k0 + k];
            fixed (byte* d = data.Array, hint = hints)
            fixed (uint* follow = next, first = starts)
            {
                byte* t = d + data.Offset;
                for (int i = 0; i < part; i += STEP)
                {
                    for (int k = 0; k < count; k++) put[k] = At(t, (k0 + k) * part + i);
                    for (int j = 0; j < STEP; j++)
                        for (int k = 0; k < count; k++) Step(ref at[k], put[k] + j, follow, first, hint, shift);
                }
                if (task + 1 < tasks) return;
                for (int i = ROWS * part; i < n; i++) Step(ref at[count - 1], At(t, i), follow, first, hint, shift); /* the rest follows the last part */
            }
        });

        Span<byte> Place(int i) => data.AsSpan((int)((long)list[i0 + i] * SEG), Math.Min((int)SEG, n - i * (int)SEG));
        byte* At(byte* t, int p) => t + (long)list[i0 + p / (int)SEG] * SEG + p % (int)SEG;
    }
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static void Step(ref uint at, byte* to, uint* next, uint* first, byte* hint, int shift)
    {
        uint a = at, b = hint[a >> shift];
        while (a >= first[b + 1]) b++;
        *to = (byte)b;
        at = next[a];
    }
}
