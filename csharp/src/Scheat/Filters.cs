// Branch filter for executables, and removal of long repeats (filters.c).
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
    private readonly record struct Region(long A, long Len, int Arch);

    private static void CodeX86(Span<byte> p, bool inverse)
    {
        int n = p.Length;
        if (n < 5) return;
        /* the encoder walks backwards, the decoder forwards: each sees what the other saw */
        for (int k = 0; k <= n - 5; k++)
        {
            int i = inverse ? k : n - 5 - k;
            if ((p[i] & 254) == 0xe8 && ((p[i + 4] + 1) & 254) == 0)
            {
                uint v = p[i + 1] | (uint)p[i + 2] << 8 | (uint)p[i + 3] << 16;
                v = inverse ? v - (uint)i : v + (uint)i;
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

    /// <summary>Executable parts of the program that starts at i. Returns their number.</summary>
    private static int Regions(ReadOnlySpan<byte> b, long i, Span<Region> o, ref long skip)
    {
        int c = 0, max = o.Length;
        ReadOnlySpan<byte> p = b[(int)i..];
        long m = p.Length;
        if (p[0] == 'M' && p[1] == 'Z')
        {                           /* Windows: PE */
            long pe = Le32(p, 60);
            if (pe < 64 || pe > 4096 || pe + 24 > m || !At(p, pe, "PE\0\0"u8)) return 0;
            uint mach = Le16(p, pe + 4), ns = Le16(p, pe + 6), opt = Le16(p, pe + 20);
            int arch = mach == 0x14c || mach == 0x8664 ? X86 : mach == 0xaa64 ? ARM64 : 0;
            for (uint k = 0; arch != 0 && k < ns && k < 96 && c < max; k++)
            {
                long s = pe + 24 + opt + 40L * k;
                if (s + 40 > m) break;
                long len = Le32(p, s + 16), off = Le32(p, s + 20);
                if ((Le32(p, s + 36) & 0x20) == 0 || off > m || len > m - off) continue; /* IMAGE_SCN_CNT_CODE */
                o[c++] = new Region(i + off, len, arch);
            }
        }
        else if (At(p, 0, "\x7f"u8) && At(p, 1, "ELF"u8) && p[5] == 1)
        { /* Linux and others: little-endian ELF */
            bool w64 = p[4] == 2;
            uint mach = Le16(p, 18);
            int arch = mach == 3 || mach == 62 ? X86 : mach == 183 ? ARM64 : 0;
            long ph = Le32(p, w64 ? 32 : 28), es = Le16(p, w64 ? 54 : 42), cnt = Le16(p, w64 ? 56 : 44);
            for (long k = 0; arch != 0 && k < cnt && k < 64 && c < max; k++)
            {
                long s = ph + es * k;
                if (es < 32 || s + 56 > m) break;
                uint flags = Le32(p, s + (w64 ? 4 : 24));
                long off = Le32(p, s + (w64 ? 8 : 4)), len = Le32(p, s + (w64 ? 32 : 16));
                if (Le32(p, s) != 1 || (flags & 1) == 0 || off > m || len > m - off) continue; /* PT_LOAD, executable */
                o[c++] = new Region(i + off, len, arch);
            }
        }
        else if (Le32(p, 0) == 0xfeedfacf)
        {                      /* macOS: 64-bit Mach-O */
            uint cpu = Le32(p, 4), cmds = Le32(p, 16);
            int arch = cpu == 0x01000007 ? X86 : cpu == 0x0100000c ? ARM64 : 0;
            long s = 32;
            for (uint k = 0; arch != 0 && k < cmds && k < 64 && c < max; k++)
            {
                if (s + 72 > m) break;
                long l = Le32(p, s + 4);
                if (Le32(p, s) == 0x19 && At(p, s + 8, "__TEXT\0"u8))
                {
                    long off = Le32(p, s + 40), len = Le32(p, s + 48);
                    if (off <= m && len <= m - off) o[c++] = new Region(i + off, len, arch);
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
                Span<byte> code = b.AsSpan((int)c[j].A, (int)c[j].Len);
                if (c[j].Arch == X86) CodeX86(code, false);
                else CodeArm64(code, false);
                list.Varint((ulong)(c[j].A - end));
                list.Varint((ulong)c[j].Len << 2 | (uint)c[j].Arch);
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
            if ((v & 3) == X86) CodeX86(code, true);
            else if ((v & 3) == ARM64) CodeArm64(code, true);
            else Env.Corrupt();
            end += gap + len;
        }
        if (r.Left != 0) Env.Corrupt();
    }
}

/// <summary>Blocks are coded in parallel and cannot see each other. Copies of DEDUP_MIN bytes or more are therefore
/// taken out first, wherever they are.</summary>
internal static unsafe class Dedup
{
    private const int DEDUP_MIN = 2048;
    private const int DEDUP_BLOCK = 64;     /* one anchor per block; matches are found at any offset */

    private static bool WorthAnchoring(byte* p)
    { /* runs and simple patterns compress well anyway */
        uint* seen = stackalloc uint[8];
        new Span<uint>(seen, 8).Clear();
        int d = 0;
        for (int i = 0; i < DEDUP_BLOCK; i++)
        {
            uint m = 1u << (p[i] & 31);
            d += (seen[p[i] >> 5] & m) == 0 ? 1 : 0;
            seen[p[i] >> 5] |= m;
        }
        return d >= 12;
    }
    /// <summary>False: nothing to do.</summary>
    public static bool Forward(byte[] data, int size, Buf o, Buf side, Hints h)
    {
        long n = size;
        if (n < 2 * DEDUP_MIN) return false;
        int bits = 10;
        while (bits < 22 && (long)DEDUP_BLOCK << bits < 2 * n) bits++;
        uint[] tab = new uint[1 << bits];                           /* block number + 1 */
        const uint mul = 0x2F0B4C47u;
        uint top = 1, roll = 0;
        for (int i = 1; i < DEDUP_BLOCK; i++) top *= mul;
        Edit[] ed = new Edit[64];
        int ne = 0;
        long done = 0, pos = 0, quiet = 0;                          /* quiet: no lookups before this position */
        Buf list = new();
        bool fresh = true;
        fixed (byte* b = data)
        {
            while (pos + DEDUP_BLOCK <= n)
            {
                if (fresh) { roll = 0; for (int i = 0; i < DEDUP_BLOCK; i++) roll = roll * mul + b[pos + i] + 1; fresh = false; }
                ref uint slot = ref tab[roll * 0x9E3779B1u >> (32 - bits)];
                if (slot != 0 && pos >= quiet)
                {
                    long src = (long)(slot - 1) * DEDUP_BLOCK, a = pos, dist = pos - src; /* source and copy must not overlap */
                    if (dist >= DEDUP_MIN && MatchLen(b + src, b + pos, DEDUP_BLOCK) == DEDUP_BLOCK)
                    {
                        long l = DEDUP_BLOCK;
                        while (l < dist && pos + l < n && b[src + l] == b[pos + l]) l++;
                        while (l < dist && a > done && src > 0 && b[src - 1] == b[a - 1]) { a--; src--; l++; }
                        /* pictures and sound lose their geometry if parts disappear */
                        bool hinted = h.N != 0 && h.At(a, a + Math.Min(l, SEG), out _);
                        if (l >= DEDUP_MIN && (!hinted || l >= 4 * SEG))
                        {
                            list.Varint((ulong)(a - done));
                            list.Varint((ulong)(l - DEDUP_MIN));
                            list.Varint((ulong)(a - src));
                            if (ne == ed.Length) Array.Resize(ref ed, ne * 2);
                            ed[ne++] = new Edit(a, l, 0);
                            pos = done = a + l;
                            fresh = true;
                            continue;
                        }
                        quiet = a + l;                              /* do not measure the same match again */
                    }
                }
                if (pos % DEDUP_BLOCK == 0 && WorthAnchoring(b + pos)) slot = (uint)(pos / DEDUP_BLOCK) + 1;
                if (pos + DEDUP_BLOCK < n) roll = (roll - (b[pos] + 1u) * top) * mul + b[pos + DEDUP_BLOCK] + 1;
                pos++;
            }
        }
        if (ne == 0) return false;
        long p = 0;
        for (int i = 0; i < ne; i++) { o.Put(data.AsSpan((int)p, (int)(ed[i].At - p))); p = ed[i].At + ed[i].Del; }
        o.Put(data.AsSpan((int)p, (int)(n - p)));
        side.Varint((ulong)ne);
        side.Put(list.Span);
        h.Remap(ed.AsSpan(0, ne));
        return true;
    }
    /// <summary>Writes exactly o.Length bytes.</summary>
    public static void Inverse(ReadOnlySpan<byte> t, Rd r, Span<byte> o)
    {
        ulong n = (ulong)t.Length, org = (ulong)o.Length, at = 0, p = 0;
        for (ulong k = r.Varint(); k != 0; k--)
        {
            ulong gap = r.Varint(), len = r.Varint() + DEDUP_MIN, dist = r.Varint();
            if (gap > n - p || gap > org - at) Env.Corrupt();
            t.Slice((int)p, (int)gap).CopyTo(o[(int)at..]);
            at += gap;
            p += gap;
            if (len < DEDUP_MIN || len > org - at || dist > at || dist < len) Env.Corrupt();
            o.Slice((int)(at - dist), (int)len).CopyTo(o[(int)at..]);
            at += len;
        }
        if (n - p != org - at || r.Left != 0) Env.Corrupt();
        t[(int)p..].CopyTo(o[(int)at..]);
    }
}
