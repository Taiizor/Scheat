// ARM64 machine code: absolute addresses in streams of their own (arm64.c).
// Copyright (c) 2026 Taiizor. MIT License.
using System;
using System.Buffers.Binary;
using static Scheat.Common;

namespace Scheat;

/// <summary>Like <see cref="Split"/>, this layer makes addresses absolute and moves them into streams of their own: calls
/// (BL), distant jumps (B), data (ADRP). An ADRP holds only the 4 KB page; the rest of the address is in one of the next
/// instructions and is moved along. The instructions stay where they are, with the opcode as the first byte instead of
/// the last.</summary>
internal static class Arm64
{
    private const int BLOCK = 4096;             /* code is recognised, and described, in blocks */
    private const int WINDOW = 8;               /* so many instructions after ADRP may hold the rest */
    private const uint NEAR_JUMP = 256;         /* shorter jumps (in instructions) are left alone */
    private const int PAGE = 4096, PER_PAGE = PAGE / 4;
    private const int CALLS = 0, JUMPS = 1, DATA = 2, STREAMS = 3;
    /* what is left of an instruction whose address was moved */
    private const uint CALL = 0x94000000, JUMP = 0x14000000, ADRP_KEPT = 0x9f00001f, OFFSET_BITS = 4095u << 10;

    private static bool IsAdrp(uint w) => (w & 0x9f000000) == 0x90000000;
    private static int Imm26(uint w) => (int)(w << 6) >> 6;
    private static int Imm21(uint w) => (int)(((w >> 5 & 0x7ffff) << 2 | (w >> 29 & 3)) << 11) >> 11;
    private static int RegD(uint w) => (int)(w & 31);
    private static int RegN(uint w) => (int)(w >> 5 & 31);
    private static uint Offset(uint w) => w >> 10 & 4095;
    /// <summary>ADD, load or store with a 12-bit offset: how far must the offset be shifted? -1: something else.</summary>
    private static int OffsetShift(uint w)
    {
        if ((w & 0xffc00000) == 0x91000000) return 0;
        int s = (int)(w >> 30) + ((w & 0x04800000) == 0x04800000 ? 4 : 0);
        return (w & 0x3b000000) != 0x39000000 || s > 4 ? -1 : s;
    }

    // ---------- recognising code ----------
    private const int LOOK = 256;               /* blocks per job */
    private struct Block
    {
        public int Score;                       /* percent of usual opcodes */
        public int Signs;                       /* what hardly occurs in other data */
        public int Phase;                       /* where instructions start, modulo 4 */
        public bool Code;
    }
    private static readonly bool[] Usual = MakeUsual();
    private static bool[] MakeUsual()
    {
        bool[] t = new bool[256];
        foreach (byte x in (ReadOnlySpan<byte>)[
            0x14, 0x17, 0x1e, 0x2a, 0x39, 0x3d, 0x4e, 0x52, 0x54, 0x6b, 0x6e, 0x71, 0x8b, 0x90, 0x91, 0x94, 0x97, 0xa9, 0xaa, 0xad, 0xb0, 0xb4, 0xb9,
            0xd0, 0xd1, 0xd2, 0xd6, 0xeb, 0xf0, 0xf1, 0xf8, 0xf9]) t[x] = true;
        return t;
    }
    private static Block Look(ReadOnlySpan<byte> b, long k)
    {
        long a = k * BLOCK, end = Math.Min(a + BLOCK, b.Length);
        Span<int> c = stackalloc int[4];
        c.Clear();
        for (long i = a; i < end; i++) if (Usual[b[(int)i]]) c[(int)(i + 1) & 3]++;
        Block x = default;
        for (int i = 1; i < 4; i++) if (c[i] > c[x.Phase]) x.Phase = i;
        for (long i = a + x.Phase; i < end && i + 4 <= b.Length; i += 4)
        {
            uint w = Le32(b, i);
            if (w == 0xd65f03c0 || (w & 0xfe007fff) == 0xa8007bfd) x.Signs++; /* RET; STP or LDP of x29 and x30 on the stack */
            if (!IsAdrp(w) || i + 8 > b.Length) continue;
            uint y = Le32(b, i + 4);
            if (RegN(y) == RegD(w) && OffsetShift(y) >= 0) x.Signs++;
        }
        x.Score = c[x.Phase] * 400 / (int)(end - a);
        return x;
    }
    private static Block[] FindCode(Env e, byte[] b, int n, Hints h)
    {
        int blocks = (int)(((long)n + BLOCK - 1) / BLOCK);
        Block[] k = new Block[blocks];
        Pool.Parallel(e, (blocks + LOOK - 1) / LOOK, j =>
        {
            for (int i = j * LOOK; i < Math.Min((j + 1) * LOOK, blocks); i++) k[i] = Look(b.AsSpan(0, n), i);
        });
        for (int i = 0; i < blocks; i++) k[i].Code = k[i].Score >= 45 && k[i].Signs >= 4 && !h.At((long)i * BLOCK, Math.Min((i + 1L) * BLOCK, n), out _);
        /* the edges of code, and small gaps */
        bool Joins(int i, int j) => k[i].Score >= 30 && k[j].Code && k[i].Phase == k[j].Phase;
        for (int i = 1; i < blocks; i++) k[i].Code |= Joins(i, i - 1);
        for (int i = blocks - 1; i-- > 0;) k[i].Code |= Joins(i, i + 1);
        for (int i = 1; i + 1 < blocks; i++)
        {
            int p = k[i - 1].Phase;
            if (k[i].Code || !k[i - 1].Code) continue;
            if ((k[i + 1].Code && k[i + 1].Phase == p) || (i + 2 < blocks && k[i + 2].Code && k[i + 2].Phase == p)) { k[i].Code = true; k[i].Phase = p; }
        }
        return k;
    }
    /// <summary>Where do pages begin? Two uses of the same address in different pages differ by one in ADRP. Returns the
    /// position of the instruction at the start of b in its page, in instructions.</summary>
    private static int PageOffset(ReadOnlySpan<byte> b)
    {
        const int N = PER_PAGE;
        int[] vote = new int[N + 1];
        (int At, int Page)[] last = new (int, int)[4096];           /* position + 1, page */
        for (int i = 0; i + 8 <= b.Length; i += 4)
        {
            uint w = Le32(b, i), x = Le32(b, i + 4);
            int s = OffsetShift(x);
            if (!IsAdrp(w) || s < 0 || RegN(x) != RegD(w)) continue;
            ref (int At, int Page) l = ref last[Offset(x) << s & 4095];
            int at = i / 4 + 1, page = Imm21(w);
            if (l.At != 0)
            {
                int d = at - l.At, less = l.Page - page, q = d / N;
                if (d % N != 0 && q < 16 && (less == q || less == q + 1))
                { /* a boundary in (u, v], or none there */
                    int u = (l.At - 1) % N, v = (at - 1) % N, y = less == q ? -1 : 1;
                    vote[u + 1] += y;
                    vote[v + 1] -= y;
                    if (u > v) vote[0] += y;
                }
            }
            l = (at, page);
        }
        int sum = 0, most = 0, best = 0;
        for (int i = 0; i < N; i++) { sum += vote[i]; if (sum > most) { most = sum; best = i; } }
        return (N - best) % N;
    }

    // ---------- the layer ----------
    /// <summary>The rest of an address, and how long to look for its place.</summary>
    private record struct Wait(uint Rest, int Until);

    /// <summary>False: nothing to do. Side information: number of regions; for each the gap before it in blocks, its length
    /// in blocks * 4 + phase, PageOffset; the number of addresses in each stream; then, coded, whether an address was moved,
    /// wherever an instruction looks like it.</summary>
    public static bool Forward(Env e, byte[] data, int n, Buf o, Buf side, Hints h)
    {
        if (n < BLOCK) return false;
        Block[] kind = FindCode(e, data, n, h);
        if (!Array.Exists(kind, x => x.Code)) return false;
        ReadOnlySpan<byte> b = data.AsSpan(0, n);
        Rc c = Rc.StartEnc();
        Prob[] flag = Prob.New(STREAMS);
        Buf[] adr = [new(), new(), new()];
        Buf list = new();
        System.Collections.Generic.List<(long A, long End, uint Par)> found = [];
        o.Need((long)n + 3);
        o.Put(b);
        Span<byte> t = o.B, be = stackalloc byte[4];
        Span<Wait> wait = stackalloc Wait[32];
        int done = 0;
        for (int k = 0; k < kind.Length;)
        {
            if (!kind[k].Code) { k++; continue; }
            int first = k, phase = kind[k].Phase;
            while (k < kind.Length && kind[k].Code && kind[k].Phase == phase) k++;
            int end = (int)Math.Min((long)k * BLOCK, n), a = Math.Min(first * BLOCK + phase, end), page = PageOffset(b[a..end]);
            wait.Clear();
            for (int i = a; i <= end - 4; i += 4)
            {
                uint w = Le32(b, i), pc = (uint)((i - a) / 4 + page + first * PER_PAGE);
                int s = -1;                                         /* the stream for v */
                uint v = 0;
                if (w == CALL) c.Prob(ref flag[CALLS], false);
                else if (w == JUMP) c.Prob(ref flag[JUMPS], false);
                else if (w >> 26 == CALL >> 26) { s = CALLS; v = pc + (uint)Imm26(w); w = CALL; }
                else if (w >> 26 == JUMP >> 26)
                {
                    uint d = (uint)Imm26(w);
                    if (d + NEAR_JUMP > 2 * NEAR_JUMP) { s = JUMPS; v = pc + d; w = JUMP; }
                }
                else if (IsAdrp(w))
                {
                    int r = RegD(w);
                    uint to = pc / PER_PAGE + (uint)Imm21(w), rest = 0;
                    wait[r].Until = 0;
                    if ((w & ~ADRP_KEPT) == 0) c.Prob(ref flag[DATA], false);
                    else if (to < 1u << 20)
                    { /* within the 4 GB that the stream can express */
                        for (int j = i + 4; j - i <= 4 * WINDOW && j <= end - 4; j += 4)
                        {
                            uint x = Le32(b, j);
                            if (IsAdrp(x) && RegD(x) == r) break;
                            int shift = OffsetShift(x);
                            if (shift < 0 || RegN(x) != r) continue;
                            if (Offset(x) << shift < PAGE) { rest = Offset(x) << shift; wait[r].Until = j; }
                            break;
                        }
                        s = DATA;
                        v = to * PAGE | rest;
                        w &= ADRP_KEPT;
                    }
                }
                else if (i > 0 && wait[RegN(w)].Until == i) w &= ~OFFSET_BITS;
                if (s >= 0)
                {
                    c.Prob(ref flag[s], true);
                    BinaryPrimitives.WriteUInt32BigEndian(be, v);
                    adr[s].Put(be);
                }
                BinaryPrimitives.WriteUInt32BigEndian(t.Slice(i, 4), w);
            }
            list.Varint((ulong)(first - (int)((done + BLOCK - 1L) / BLOCK)));
            list.Varint((ulong)(k - first) << 2 | (uint)phase);
            list.Varint((ulong)page);
            found.Add(((long)first * BLOCK + phase, end, PAR_ARM64 | (uint)phase));
            done = end;
        }
        long sum = 0;
        foreach (Buf s in adr) sum += s.N / 4;
        if (sum < 64) { o.N = 0; return false; }
        while (o.N % 4 != 0) o.U8(0);                               /* keep the addresses aligned */
        side.Varint((ulong)found.Count);
        side.Put(list.Span);
        foreach (Buf s in adr) { side.Varint((ulong)s.N / 4); o.Put(s.Span); }
        c.Finish();
        side.Put(c.Out.Span);
        h.AddCode(found);
        return true;
    }

    /// <summary>side[start, start + sn): the side information. Writes all of o.</summary>
    public static void Inverse(ReadOnlySpan<byte> t, byte[] side, int start, int sn, Span<byte> o)
    {
        int org = o.Length;
        ulong limit = (ulong)(org / BLOCK);
        Rd r = new(side, start, sn);
        ulong regions = r.Varint();
        if (regions > limit + 1) Env.Corrupt();
        (ulong Gap, ulong V, ulong Page)[] list = new (ulong, ulong, ulong)[(int)regions];
        for (int i = 0; i < list.Length; i++) { list[i].Gap = r.Varint(); list[i].V = r.Varint(); list[i].Page = r.Varint(); }
        long at = (org + 3L) & ~3L;
        if (t.Length < at || (t.Length - at) % 4 != 0) Env.Corrupt();
        Span<int> next = stackalloc int[STREAMS], stop = stackalloc int[STREAMS]; /* of each stream, in t */
        for (int i = 0; i < STREAMS; i++)
        {
            ulong k = r.Varint();
            if (k > (ulong)(t.Length - at) / 4) Env.Corrupt();
            next[i] = (int)at;
            at += 4 * (long)k;
            stop[i] = (int)at;
        }
        if (at != t.Length) Env.Corrupt();
        int left = r.Left;
        Rc c = Rc.StartDec(side, r.Bytes((ulong)left), left);
        Prob[] flag = Prob.New(STREAMS);
        Span<Wait> wait = stackalloc Wait[32];
        t[..org].CopyTo(o);
        int done = 0;
        foreach ((ulong gap, ulong v, ulong page) in list)
        {
            ulong first = (ulong)((done + BLOCK - 1L) / BLOCK);
            if (gap > limit || v >> 2 > limit + 1 || (first + gap) * BLOCK > (ulong)org || page >= PER_PAGE) Env.Corrupt();
            first += gap;
            int a = (int)Math.Min((long)first * BLOCK + (long)(v & 3), org), end = (int)Math.Min((long)(first + (v >> 2)) * BLOCK, org);
            wait.Clear();
            for (int i = a; i <= end - 4; i += 4)
            {
                uint w = Be32(t, i), pc = (uint)((i - a) / 4) + (uint)page + (uint)first * PER_PAGE;
                if (w is CALL or JUMP)
                {
                    int s = w == CALL ? CALLS : JUMPS;
                    if (c.Prob(ref flag[s], false)) w |= (Next(t, next, stop, s) - pc) & 0x3ffffff;
                }
                else if (IsAdrp(w))
                {
                    wait[RegD(w)].Until = 0;
                    if ((w & ~ADRP_KEPT) == 0 && c.Prob(ref flag[DATA], false))
                    {
                        uint x = Next(t, next, stop, DATA), d = x / PAGE - pc / PER_PAGE;
                        wait[RegD(w)] = new Wait(x % PAGE, (int)Math.Min(i + 4L * WINDOW, int.MaxValue));
                        w |= (d & 3) << 29 | (d >> 2 & 0x7ffff) << 5;
                    }
                }
                else if (wait[RegN(w)].Until != 0 && wait[RegN(w)].Until >= i)
                {
                    int s = OffsetShift(w);
                    if (s >= 0)
                    {
                        ref Wait l = ref wait[RegN(w)];
                        if (Offset(w) == 0) w |= l.Rest >> s << 10;
                        l.Until = 0;
                    }
                }
                BinaryPrimitives.WriteUInt32LittleEndian(o.Slice(i, 4), w);
            }
            done = end;
        }
        for (int i = 0; i < STREAMS; i++) if (next[i] != stop[i]) Env.Corrupt();
    }
    private static uint Next(ReadOnlySpan<byte> t, Span<int> next, ReadOnlySpan<int> stop, int s)
    {
        if (next[s] == stop[s]) Env.Corrupt();
        next[s] += 4;
        return Be32(t, next[s] - 4);
    }
}
