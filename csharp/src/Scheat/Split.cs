// x86 machine code: absolute addresses in streams of their own (split.c).
// Copyright (c) 2026 Taiizor. MIT License.
using System;
using System.Buffers.Binary;
using System.Runtime.CompilerServices;
using static Scheat.Common;

namespace Scheat;

/// <summary>Calls, jumps and (in 64-bit code) data accesses contain an address relative to the instruction, so the same
/// target looks different everywhere it is used. This layer makes these addresses absolute and moves them out of the code
/// into three streams: calls, jumps, data. The code without them repeats far better, and so do the addresses among
/// themselves.</summary>
internal static class Split
{
    private const int BLOCK = 4096;             /* code is recognised, and described, in blocks */
    private const uint REACH = 1u << 27;        /* addresses further away than this are not touched */
    private const int CALLS = 0, JUMPS = 1, DATA = 2, STREAMS = 3;
    private const int CONTEXTS = 258 + 256;

    /// <summary>Opcodes that are often followed by a ModRM byte and an address. 1: one-byte opcodes, 2: after 0x0f.</summary>
    private static readonly byte[] Opcodes = MakeOpcodes();
    private static byte[] MakeOpcodes()
    {
        byte[] op = new byte[256];
        ReadOnlySpan<byte> one = [
            0x03, 0x0b, 0x23, 0x2b, 0x33, 0x38, 0x39, 0x3a, 0x3b, 0x63, 0x80, 0x81, 0x83, 0x85, 0x88, 0x89, 0x8a, 0x8b, 0x8d, 0xc6, 0xc7, 0xf6, 0xff,
        ];
        ReadOnlySpan<byte> two = [
            0x10, 0x11, 0x12, 0x16, 0x28, 0x29, 0x2e, 0x2f, 0x54, 0x57, 0x58, 0x59, 0x5c, 0x5e, 0x6e, 0x6f, 0x7f, 0xaf, 0xb1, 0xb6, 0xb7, 0xbe, 0xbf,
            0xc1, 0xef,
        ];
        foreach (byte x in one) op[x] |= 1;
        foreach (byte x in two) op[x] |= 2;
        return op;
    }
    /// <summary>May an address follow the byte x, which comes after q and p? Returns its stream (-1: no) and the context for
    /// the decision.</summary>
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static int Follows(int q, int p, int x, bool x64, out int ctx)
    {
        ctx = p;
        if (x == 0xe8) return CALLS;
        ctx = 256;
        if (x == 0xe9) return JUMPS;
        ctx = 257;
        if (p == 0x0f && (x & 0xf0) == 0x80) return JUMPS;
        ctx = 258 + p;
        return x64 && (x & 0xc7) == 5 && (Opcodes[p] & (q == 0x0f ? 3 : 1)) != 0 ? DATA : -1; /* RIP-relative */
    }
    /// <summary>0, -4: left to the linker.</summary>
    private static bool Plausible(uint r) => r != 0 && r != 0xfffffffcu && r + REACH < 2 * REACH;

    // ---------- recognising code ----------
    private const int LOOK = 256;               /* blocks per job */
    private struct Block
    {
        public byte Good;
        public bool Code, Wide;                 /* Wide: much 64-bit code */
    }
    private static Block Look(ReadOnlySpan<byte> b, long k)
    {
        int all = 0, wide = 0;
        Span<int> at = stackalloc int[4];       /* short distances by position */
        at.Clear();
        for (long i = k * BLOCK, stop = Math.Min((k + 1) * BLOCK, b.Length - 7L); i < stop; i++)
        {
            ReadOnlySpan<byte> w = b.Slice((int)i, 8);
            byte x = w[0], y = w[1];
            int top;                            /* top byte of a distance: short either way? */
            if ((x & 254) == 0xe8) top = w[4];
            else if ((x == 0x0f && (y & 0xf0) == 0x80) || (x == 0xff && y == 0x15)) top = w[5];
            else if ((x & 0xf8) == 0x48 && (y is 0x8b or 0x8d or 0x89))
            {
                wide++;
                if ((w[2] & 0xc7) != 5) continue;
                top = w[6];
            }
            else continue;
            all++;
            at[(int)i & 3] += top is 0 or 255 ? 1 : 0;
        }
        int good = at[0] + at[1] + at[2] + at[3];
        /* most of them at the same position modulo 4: numbers, or code of another processor */
        bool uneven = Math.Max(Math.Max(at[0], at[1]), Math.Max(at[2], at[3])) * 2 > good;
        return new Block { Good = (byte)Math.Min(good, 255), Code = good >= 10 && good * 3 >= all && !uneven, Wide = wide >= 24 };
    }
    /// <summary>Marks the blocks that contain code.</summary>
    private static Block[] FindCode(Env e, byte[] b, int n, Hints h)
    {
        int blocks = (int)(((long)n + BLOCK - 1) / BLOCK);
        Block[] k = new Block[blocks];
        Pool.Parallel(e, (blocks + LOOK - 1) / LOOK, j =>
        {
            for (int i = j * LOOK; i < Math.Min((j + 1) * LOOK, blocks); i++) k[i] = Look(b.AsSpan(0, n), i);
        });
        for (int i = 0; i < blocks; i++) if (k[i].Code && h.At((long)i * BLOCK, Math.Min((i + 1L) * BLOCK, n), out _)) k[i].Code = false;
        /* the edges of code, and small gaps */
        for (int i = 1; i < blocks; i++) k[i].Code |= k[i - 1].Code && k[i].Good >= 4;
        for (int i = blocks - 1; i-- > 0;) k[i].Code |= k[i + 1].Code && k[i].Good >= 4;
        for (int i = 1; i + 1 < blocks; i++) k[i].Code |= k[i - 1].Code && (k[i + 1].Code || (i + 2 < blocks && k[i + 2].Code));
        return k;
    }

    // ---------- the layer ----------
    /// <summary>False: nothing to do. Side information: number of regions; for each the gap before it and its length * 2 +
    /// 64-bit, in blocks; the number of addresses in each stream; then, coded, whether an address was moved, wherever one may
    /// follow.</summary>
    public static bool Forward(Env e, byte[] data, int n, Buf o, Buf side, Hints h)
    {
        if (n < BLOCK) return false;
        Block[] kind = FindCode(e, data, n, h);
        ReadOnlySpan<byte> b = data.AsSpan(0, n);
        Rc c = Rc.StartEnc();
        Prob[] flag = Prob.New(CONTEXTS);
        Buf[] adr = [new(), new(), new()];
        Buf list = new();
        System.Collections.Generic.List<Edit> ed = [];
        o.Need((long)n + 3);
        byte[] t = o.B;
        int at = o.N, done = 0;
        Span<byte> be = stackalloc byte[4];
        for (int k = 0; k < kind.Length;)
        {
            if (!kind[k].Code) { k++; continue; }
            int first = k, wide = 0;
            for (; k < kind.Length && kind[k].Code; k++) wide += kind[k].Wide ? 1 : 0;
            bool x64 = wide * 4 > k - first;
            int a = first * BLOCK, end = (int)Math.Min((long)k * BLOCK, n);
            b[done..a].CopyTo(t.AsSpan(at));
            at += a - done;
            int before = at;
            byte q = 0, p = 0;
            if (a > 0) { q = b[a - 2]; p = b[a - 1]; }
            for (int i = a; i < end;)
            {
                byte x = b[i++];
                t[at++] = x;
                if (end - i >= 4)
                {
                    int s = Follows(q, p, x, x64, out int ctx);
                    if (s >= 0)
                    {
                        uint r = Le32(b, i);
                        if (c.Prob(ref flag[ctx], Plausible(r)))
                        {
                            i += 4;
                            BinaryPrimitives.WriteUInt32BigEndian(be, r + (uint)i);
                            adr[s].Put(be);
                            q = b[i - 2];
                            p = b[i - 1];
                            continue;
                        }
                    }
                }
                q = p;
                p = x;
            }
            list.Varint((ulong)(first - (int)((done + BLOCK - 1L) / BLOCK)));
            list.Varint((ulong)(k - first) << 1 | (x64 ? 1ul : 0));
            ed.Add(new Edit(a, end - a, at - before));
            done = end;
        }
        long sum = 0;
        foreach (Buf s in adr) sum += s.N / 4;
        if (sum < 64) { o.N = 0; return false; }
        b[done..].CopyTo(t.AsSpan(at));
        at += n - done;
        while (at % 4 != 0) t[at++] = 0;        /* keep the addresses aligned */
        o.N = at;
        side.Varint((ulong)ed.Count);
        side.Put(list.Span);
        foreach (Buf s in adr) { side.Varint((ulong)s.N / 4); o.Put(s.Span); }
        c.Finish();
        side.Put(c.Out.Span);
        h.Remap(ed.ToArray());
        return true;
    }

    /// <summary>side[at, at + sn): the side information. Writes all of o.</summary>
    public static void Inverse(ReadOnlySpan<byte> t, byte[] side, int at, int sn, Span<byte> o)
    {
        int org = o.Length;
        ulong limit = (ulong)(org / BLOCK);
        Rd r = new(side, at, sn);
        ulong regions = r.Varint();
        if (regions > limit + 1) Env.Corrupt();
        (ulong Gap, ulong V)[] list = new (ulong, ulong)[(int)regions];
        for (int i = 0; i < list.Length; i++) { list[i].Gap = r.Varint(); list[i].V = r.Varint(); }
        Span<int> next = stackalloc int[STREAMS], last = stackalloc int[STREAMS]; /* of each stream, in t */
        int sum = 0;
        for (int i = 0; i < STREAMS; i++)
        {
            ulong v = r.Varint();
            if (v > (ulong)(org / 4 - sum)) Env.Corrupt();
            last[i] = (int)v;
            sum += (int)v;
        }
        int rest = org - 4 * sum;               /* all but the addresses */
        long begin = (rest + 3L) & ~3L;
        if (t.Length != begin + 4L * sum) Env.Corrupt();
        for (int i = 0; i < STREAMS; i++)
        {
            next[i] = (int)begin;
            begin += 4L * last[i];
            last[i] = (int)begin;
        }
        ReadOnlySpan<byte> code = t[..rest];
        int left = r.Left;
        Rc c = Rc.StartDec(side, r.Bytes((ulong)left), left);
        Prob[] flag = Prob.New(CONTEXTS);
        int at0 = 0, d = 0;                     /* places in the code and in the output */
        for (int k = 0; k <= list.Length; k++)
        {
            int a = org, end = org;
            bool x64 = false;
            if (k < list.Length)
            {
                ulong gap = list[k].Gap, v = list[k].V;
                if (gap > limit || v >> 1 > limit + 1) Env.Corrupt();
                long start = ((d + BLOCK - 1L) / BLOCK + (long)gap) * BLOCK;
                if (start > org) Env.Corrupt();
                a = (int)start;
                end = (int)Math.Min(start + (long)(v >> 1) * BLOCK, org);
                x64 = (v & 1) != 0;
            }
            if (a - d > rest - at0) Env.Corrupt();
            code.Slice(at0, a - d).CopyTo(o[d..]);
            at0 += a - d;
            d = a;
            byte q = 0, p = 0;
            if (d > 0) { q = o[d - 2]; p = o[d - 1]; }
            while (d < end)
            {
                if (at0 == rest) Env.Corrupt();
                byte x = code[at0++];
                o[d++] = x;
                if (end - d >= 4)
                {
                    int s = Follows(q, p, x, x64, out int ctx);
                    if (s >= 0 && c.Prob(ref flag[ctx], false))
                    {
                        if (next[s] == last[s]) Env.Corrupt();
                        BinaryPrimitives.WriteUInt32LittleEndian(o.Slice(d, 4), Be32(t, next[s]) - (uint)(d + 4));
                        next[s] += 4;
                        d += 4;
                        q = o[d - 2];
                        p = o[d - 1];
                        continue;
                    }
                }
                q = p;
                p = x;
            }
        }
        if (at0 != rest) Env.Corrupt();
        for (int i = 0; i < STREAMS; i++) if (next[i] != last[i]) Env.Corrupt();
    }
}
