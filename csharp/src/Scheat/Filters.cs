// Branch filter for ARM64 executables, and removal of long repeats (filters.c).
// Copyright (c) 2026 Taiizor. MIT License.
using System;
using System.Buffers.Binary;
using static Scheat.Common;

namespace Scheat;

/// <summary>Calls and jumps hold distances relative to their own position. Turned into absolute targets, calls of
/// the same function look the same everywhere.</summary>
internal static class Branch
{
    private const int X86 = 1, ARM64 = 2;
    private readonly record struct Region(long A, long Len);

    /// <summary>Only for archives made before 1.2; now the split layer does this better. The encoder walked
    /// backwards.</summary>
    private static void InverseX86(Span<byte> p)
    {
        for (int i = 0; i <= p.Length - 5; i++)
        {
            if ((p[i] & 254) == 0xe8 && ((p[i + 4] + 1) & 254) == 0)
            {
                uint v = p[i + 1] | (uint)p[i + 2] << 8 | (uint)p[i + 3] << 16;
                v -= (uint)i;
                p[i + 1] = (byte)v;
                p[i + 2] = (byte)(v >> 8);
                p[i + 3] = (byte)(v >> 16);
            }
        }
    }
    private static void CodeArm64(Span<byte> p, bool inverse)
    {
        for (int i = 0; i <= p.Length - 4; i += 4)
        {
            uint v = Le32(p, i);
            if (v >> 26 != 0x25) continue;                          /* BL */
            uint t = (inverse ? v - (uint)(i >> 2) : v + (uint)(i >> 2)) & 0x3ffffff;
            BinaryPrimitives.WriteUInt32LittleEndian(p.Slice(i, 4), 0x25u << 26 | t);
        }
    }

    /// <summary>Executable parts of the ARM64 program that starts at i; the end of the data may cut them off. Returns
    /// their number.</summary>
    private static int Regions(ReadOnlySpan<byte> b, long i, Span<Region> o, ref long skip)
    {
        int c = 0, max = o.Length;
        ReadOnlySpan<byte> p = b[(int)i..];
        long m = p.Length;
        if (p[0] == 'M' && p[1] == 'Z')
        {                           /* Windows: PE */
            long pe = Le32(p, 60);
            if (pe < 64 || pe > 4096 || pe + 24 > m || !At(p, pe, "PE\0\0"u8)) return 0;
            if (Le16(p, pe + 4) != 0xaa64) return 0;
            uint ns = Le16(p, pe + 6), opt = Le16(p, pe + 20);
            for (uint k = 0; k < ns && k < 96 && c < max; k++)
            {
                long s = pe + 24 + opt + 40L * k;
                if (s + 40 > m) break;
                long len = Le32(p, s + 16), off = Le32(p, s + 20);
                if ((Le32(p, s + 36) & 0x20) == 0 || off > m) continue; /* IMAGE_SCN_CNT_CODE */
                o[c++] = new Region(i + off, Math.Min(len, m - off));
            }
        }
        else if (At(p, 0, "\x7f"u8) && At(p, 1, "ELF"u8) && p[5] == 1)
        { /* Linux and others: little-endian ELF */
            bool w64 = p[4] == 2;
            if (Le16(p, 18) != 183) return 0;
            long ph = Le32(p, w64 ? 32 : 28), es = Le16(p, w64 ? 54 : 42), cnt = Le16(p, w64 ? 56 : 44);
            for (long k = 0; k < cnt && k < 64 && c < max; k++)
            {
                long s = ph + es * k;
                if (es < 32 || s + 56 > m) break;
                uint flags = Le32(p, s + (w64 ? 4 : 24));
                long off = Le32(p, s + (w64 ? 8 : 4)), len = Le32(p, s + (w64 ? 32 : 16));
                if (Le32(p, s) != 1 || (flags & 1) == 0 || off > m) continue; /* PT_LOAD, executable */
                o[c++] = new Region(i + off, Math.Min(len, m - off));
            }
        }
        else if (Le32(p, 0) == 0xfeedfacf)
        {                      /* macOS: 64-bit Mach-O */
            if (Le32(p, 4) != 0x0100000c) return 0;
            uint cmds = Le32(p, 16);
            long s = 32;
            for (uint k = 0; k < cmds && k < 64 && c < max; k++)
            {
                if (s + 72 > m) break;
                long l = Le32(p, s + 4);
                if (Le32(p, s) == 0x19 && At(p, s + 8, "__TEXT\0"u8))
                {
                    long off = Le32(p, s + 40), len = Le32(p, s + 48);
                    if (off <= m) o[c++] = new Region(i + off, Math.Min(len, m - off));
                }
                if (l < 8 || l > m - s) break;
                s += l;
            }
        }
        for (int k = 0; k < c; k++) skip = Math.Max(skip, o[k].A + o[k].Len - i);
        return c;
    }

    /// <summary>Returns the filtered data: b itself if <paramref name="owned"/>, else a copy. Null: nothing to do.</summary>
    public static byte[]? Forward(byte[] b, int n, bool owned, Buf side)
    {
        long end = 0;
        ulong regions = 0;
        Buf list = new();
        Span<Region> c = stackalloc Region[96];
        for (long i = 0; i + 256 < n;)
        {
            long skip = 0;
            int k = 0;
            byte c0 = b[i], c1 = b[i + 1];
            if ((c0 == 'M' && c1 == 'Z') || (c0 == 0x7f && c1 == 'E') || (c0 == 0xcf && c1 == 0xfa)) k = Regions(b.AsSpan(0, n), i, c, ref skip);
            for (int j = 0; j < k; j++)
            {
                if (c[j].A < end || c[j].Len < 64) continue;        /* regions must be ordered and disjoint */
                if (!owned)
                { /* never touch the caller's data */
                    b = b.AsSpan(0, n).ToArray();
                    owned = true;
                }
                CodeArm64(b.AsSpan((int)c[j].A, (int)c[j].Len), false);
                list.Varint((ulong)(c[j].A - end));
                list.Varint((ulong)c[j].Len << 2 | ARM64);
                end = c[j].A + c[j].Len;
                regions++;
            }
            i += skip != 0 ? skip : 1;
        }
        if (regions == 0) return null;
        side.Varint(regions);
        side.Put(list.Span);
        return b;
    }
    public static void Inverse(Span<byte> b, Rd r)
    {
        ulong n = (ulong)b.Length, end = 0;
        for (ulong k = r.Varint(); k != 0; k--)
        {
            ulong gap = r.Varint(), v = r.Varint(), len = v >> 2;
            if (gap > n - end || len > n - end - gap) Env.Corrupt();
            Span<byte> code = b.Slice((int)(end + gap), (int)len);
            if ((v & 3) == X86) InverseX86(code);
            else if ((v & 3) == ARM64) CodeArm64(code, true);
            else Env.Corrupt();
            end += gap + len;
        }
        if (r.Left != 0) Env.Corrupt();
    }
}

/// <summary>Groups are coded in parallel and cannot see each other, so long copies of earlier data are taken out first.
/// Copies the coder would find itself are better left to it, unless they are very long.</summary>
internal static unsafe class Dedup
{
    /// <summary>The kinds of layer: the old layout, and the one for shorter copies.</summary>
    public const int LONG = 3, COPIES = 5;
    private const int DEDUP_MIN = 2048;         /* smallest copy in the old layout */
    private const int NEAR_MIN = 8192;          /* if the coder sees the source, too: it needs few bits for a copy */
    private const int SHORT_MIN = 256;          /* if it probably does not, or in machine code and other binary data */
    private const int ANCHOR = 32;              /* one anchor per block of this size; matches are found at any offset */
    private const int ALIGN = 4;                /* what is left must not lose its alignment */

    private static bool WorthAnchoring(byte* p)
    { /* runs and simple patterns compress well anyway */
        uint* seen = stackalloc uint[8];
        new Span<uint>(seen, 8).Clear();
        int d = 0;
        for (int i = 0; i < ANCHOR; i++)
        {
            uint m = 1u << (p[i] & 31);
            d += (seen[p[i] >> 5] & m) == 0 ? 1 : 0;
            seen[p[i] >> 5] |= m;
        }
        return d >= 8;
    }
    private static bool IsText(byte* p)
    {
        int t = 0;
        for (int i = 0; i < ANCHOR; i++) t += p[i] is (>= 32 and < 127) or 10 or 13 or 9 ? 1 : 0;
        return t >= ANCHOR - ANCHOR / 8;
    }
    /// <summary>Copies in the new layout.</summary>
    private sealed class Model
    {
        private readonly NumModel _gap = new(), _len = new(), _dist = new();
        private readonly Prob[] _same = Prob.New(1);
        private uint _last;

        /// <summary>len: in units of ALIGN beyond SHORT_MIN.</summary>
        public void Code(Rc c, ref uint gap, ref uint len, ref uint dist)
        {
            gap = c.Num(_gap, gap);
            len = c.Num(_len, len);
            if (!c.Prob(ref _same[0], dist == _last)) _last = c.Num(_dist, dist);
            dist = _last;
        }
    }

    /// <summary>Returns the kind of layer, 0: nothing to do. groups: how many the coder will probably form.</summary>
    public static int Forward(byte[] data, int size, long groups, Buf o, Buf side, Hints h)
    {
        long n = size;
        if (n < 2 * DEDUP_MIN) return 0;
        int bits = 10;
        while (bits < 23 && (long)ANCHOR << bits < 2 * n) bits++;
        uint[] tab = new uint[1 << bits];                           /* block number + 1 */
        long zone = groups > 1 ? n / groups + 1 : n;
        const uint mul = 0x2F0B4C47u;
        uint top = 1, roll = 0;
        for (int i = 1; i < ANCHOR; i++) top *= mul;
        System.Collections.Generic.List<(long At, long Src, long Len)> copies = [];
        int layer = LONG;
        long done = 0, pos = 0, quiet = 0;                          /* quiet: no lookups before this position */
        bool fresh = true;
        fixed (byte* b = data)
        {
            while (pos + ANCHOR <= n)
            {
                if (fresh) { roll = 0; for (int i = 0; i < ANCHOR; i++) roll = roll * mul + b[pos + i] + 1; fresh = false; }
                ref uint slot = ref tab[roll * 0x9E3779B1u >> (32 - bits)];
                if (slot != 0 && pos >= quiet)
                {
                    long src = (long)(slot - 1) * ANCHOR, a = pos, dist = pos - src; /* source and copy must not overlap */
                    if (dist >= DEDUP_MIN && MatchLen(b + src, b + pos, ANCHOR) == ANCHOR)
                    {
                        long l = MatchLen(b + src, b + pos, (int)Math.Min(dist, n - pos));
                        while (l < dist && a > done && src > 0 && b[src - 1] == b[a - 1]) { a--; src--; l++; }
                        l -= l % ALIGN;
                        long min = zone < n && (src / zone != a / zone || !IsText(b + pos)) ? SHORT_MIN : NEAR_MIN;
                        /* pictures and sound lose their geometry if parts disappear */
                        if (l >= min && (l >= 4 * SEG || h.N == 0 || !h.At(a, a + Math.Min(l, SEG), out _)))
                        {
                            copies.Add((a, src, l));
                            if (l < DEDUP_MIN) layer = COPIES;
                            pos = done = a + l;
                            fresh = true;
                            continue;
                        }
                        quiet = a + l;                              /* do not measure the same match again */
                    }
                }
                if (pos % ANCHOR == 0 && WorthAnchoring(b + pos)) slot = (uint)(pos / ANCHOR) + 1;
                if (pos + ANCHOR < n) roll = (roll - (b[pos] + 1u) * top) * mul + b[pos + ANCHOR] + 1;
                pos++;
            }
        }
        if (copies.Count == 0) return 0;
        Edit[] ed = new Edit[copies.Count];
        Rc c = Rc.StartEnc();
        Model m = new();
        long p = 0;
        side.Varint((ulong)ed.Length);
        for (int i = 0; i < ed.Length; i++)
        {
            (long at, long src, long len) = copies[i];
            o.Put(data.AsSpan((int)p, (int)(at - p)));
            if (layer == COPIES)
            {
                uint gap = (uint)(at - p), units = (uint)((len - SHORT_MIN) / ALIGN), dist = (uint)(at - src);
                m.Code(c, ref gap, ref units, ref dist);
            }
            else
            {
                side.Varint((ulong)(at - p));
                side.Varint((ulong)(len - DEDUP_MIN));
                side.Varint((ulong)(at - src));
            }
            ed[i] = new Edit(at, len, 0);
            p = at + len;
        }
        o.Put(data.AsSpan((int)p, (int)(n - p)));
        if (layer == COPIES) { c.Finish(); side.Put(c.Out.Span); }
        h.Remap(ed);
        return layer;
    }
    /// <summary>side[start, start + sn): the side information. Writes exactly o.Length bytes.</summary>
    public static void Inverse(int layer, ReadOnlySpan<byte> t, byte[] side, int start, int sn, Span<byte> o)
    {
        Rd r = new(side, start, sn);
        ulong n = (ulong)t.Length, org = (ulong)o.Length, at = 0, p = 0, count = r.Varint();
        Rc? c = null;
        Model m = new();
        if (layer == COPIES)
        {
            if (count > org / SHORT_MIN) Env.Corrupt();
            int left = r.Left;
            c = Rc.StartDec(side, r.Bytes((ulong)left), left);
        }
        for (ulong k = count; k != 0; k--)
        {
            ulong gap, len, dist;
            if (c != null)
            {
                uint g = 0, l = 0, d = 0;
                m.Code(c, ref g, ref l, ref d);
                (gap, len, dist) = (g, (ulong)l * ALIGN + SHORT_MIN, d);
            }
            else
            {
                gap = r.Varint();
                len = r.Varint() + DEDUP_MIN;
                dist = r.Varint();
                if (len < DEDUP_MIN) Env.Corrupt();
            }
            if (gap > n - p || gap > org - at) Env.Corrupt();
            t.Slice((int)p, (int)gap).CopyTo(o[(int)at..]);
            at += gap;
            p += gap;
            if (len > org - at || dist > at || dist < len) Env.Corrupt();
            o.Slice((int)(at - dist), (int)len).CopyTo(o[(int)at..]);
            at += len;
        }
        if (n - p != org - at || r.Left != 0) Env.Corrupt();
        t[(int)p..].CopyTo(o[(int)at..]);
    }
}
