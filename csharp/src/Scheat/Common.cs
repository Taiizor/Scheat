// Errors, buffers, checksums, tables, arithmetic coder (common.h, common.c).
// Copyright (c) 2026 Taiizor. MIT License.
using System;
using System.Buffers.Binary;
using System.Diagnostics.CodeAnalysis;
using System.Numerics;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Threading;

namespace Scheat;

/// <summary>What a frame may use. Failures travel as exceptions and the garbage collector owns the memory,
/// so there is no list of allocations as in C.</summary>
internal sealed class Env(int threads, CancellationToken cancel)
{
    public readonly int Threads = threads;
    public readonly CancellationToken Cancel = cancel;

    [DoesNotReturn]
    public static void Fail(ScheatErrorCode code) => throw new ScheatException(code);

    [DoesNotReturn]
    public static void Corrupt() => throw new ScheatException(ScheatErrorCode.Corrupt);
}

/// <summary>Growable byte buffer.</summary>
internal sealed class Buf
{
    public byte[] B = [];
    /// <summary>Where the next byte goes. The content is B[Start, N).</summary>
    public int N;
    public readonly int Start;
    private int _cap;
    private readonly long _max = Array.MaxLength;
    private readonly ScheatErrorCode _full = ScheatErrorCode.OutOfMemory;

    public Buf() { }
    /// <summary>More than max bytes mean damaged data.</summary>
    public Buf(long max)
    {
        _max = max;
        _full = ScheatErrorCode.Corrupt;
    }
    /// <summary>Writes into existing memory. If it is not enough, the data is damaged.</summary>
    public Buf(ArraySegment<byte> place) : this((long)place.Offset + place.Count)
    {
        B = place.Array!;
        N = Start = place.Offset;
        _cap = place.Offset + place.Count;
    }
    public int Count => N - Start;
    public ReadOnlySpan<byte> Span => B.AsSpan(Start, N - Start);

    public void Need(long extra)
    {
        if (_cap - N < extra) Grow(extra);
    }
    private void Grow(long extra)
    {
        long want = N + extra;
        if (want > _max) Env.Fail(_full);
        long c = Math.Min(Math.Max(_cap == 0 ? 256 : 2L * _cap, want), _max);
        byte[] q = GC.AllocateUninitializedArray<byte>((int)c);
        B.AsSpan(0, N).CopyTo(q);
        B = q;
        _cap = q.Length;
    }
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    public void U8(uint v)
    {
        if (N >= _cap) Grow(1);
        B[N++] = (byte)v;
    }
    /// <summary>Makes gaps around every piece of B[from, N): before and after bytes.</summary>
    public void Spread(int from, long piece, int before, int after)
    {
        long n = N - from, k = (n + piece - 1) / piece, add = before + after;
        Need(k * add);
        for (long i = k; i-- > 0;)
            B.AsSpan((int)(from + i * piece), (int)Math.Min(piece, n - i * piece)).CopyTo(B.AsSpan((int)(from + i * (piece + add) + before)));
        N += (int)(k * add);
    }
    public void Put(ReadOnlySpan<byte> p)
    {
        Need(p.Length);
        p.CopyTo(B.AsSpan(N));
        N += p.Length;
    }
    public void Varint(ulong v)
    {
        while (v >= 128) { U8((uint)(v & 127) | 128); v >>= 7; }
        U8((uint)v);
    }
    public void Le64(ulong v)
    {
        Need(8);
        BinaryPrimitives.WriteUInt64LittleEndian(B.AsSpan(N), v);
        N += 8;
    }
    public void Be32(uint v)
    {
        Need(4);
        BinaryPrimitives.WriteUInt32BigEndian(B.AsSpan(N), v);
        N += 4;
    }
}

/// <summary>Bounded reader for the bytes [start, start + n) of an array.</summary>
internal sealed class Rd(byte[] b, int start, int n)
{
    private readonly byte[] _b = b;
    private readonly int _end = start + n;
    private int _pos = start;

    public int Left => _end - _pos;

    /// <summary>Skips n bytes and returns the index of the first one in the array.</summary>
    public int Bytes(ulong n)
    {
        if (n > (ulong)(_end - _pos)) Env.Corrupt();
        int p = _pos;
        _pos += (int)n;
        return p;
    }
    public uint U8() => _b[Bytes(1)];
    public ulong Varint()
    {
        ulong v = 0;
        for (int s = 0; s < 64; s += 7)
        {
            uint b = U8();
            if (s == 63 && b > 1) break;
            v |= (ulong)(b & 127) << s;
            if (b < 128) return v;
        }
        Env.Corrupt();
        return 0;
    }
}

/// <summary>Memory that the garbage collector does not move, aligned to 64 bytes. The owner must stay
/// reachable while the pointer is in use (<see cref="GC.KeepAlive"/>).</summary>
internal sealed unsafe class Block
{
    private readonly byte[] _a;
    public readonly byte* P;
    public readonly long Size;

    public Block(long n, bool zero = true)
    {
        if (n > Array.MaxLength - 64) Env.Fail(ScheatErrorCode.OutOfMemory);
        int len = (int)n + 64;
        _a = zero ? GC.AllocateArray<byte>(len, pinned: true) : GC.AllocateUninitializedArray<byte>(len, pinned: true);
        P = (byte*)(((nuint)Unsafe.AsPointer(ref MemoryMarshal.GetArrayDataReference(_a)) + 63) & ~(nuint)63);
        Size = n;
    }
    /// <summary>Copies a block of the same size.</summary>
    public void CopyFrom(Block w)
    {
        Buffer.MemoryCopy(w.P, P, Size, w.Size);
        GC.KeepAlive(this);
        GC.KeepAlive(w);
    }
}

/// <summary>Adaptive bit: average of a fast and a slow estimate.</summary>
internal struct Prob
{
    public ushort Fast, Slow;

    public static Prob[] New(int n)
    {
        Prob[] p = new Prob[n];
        Array.Fill(p, new Prob { Fast = 32768, Slow = 32768 });
        return p;
    }
}

/// <summary>Adaptive statistics for numbers of unknown size.</summary>
internal sealed class NumModel
{
    public readonly Prob[] Len = Prob.New(40), Top = Prob.New(40);

    public void CopyFrom(NumModel m)
    {
        m.Len.CopyTo(Len, 0);
        m.Top.CopyTo(Top, 0);
    }
}

internal static unsafe class Common
{
    /// <summary>Size of a segment.</summary>
    public const int SEG = 32768;
    public const int SEG_GEN = 0, SEG_MONO = 1, SEG_STEREO = 2, SEG_PIX8 = 3, SEG_RAW = 4, SEG_TEXT = 5, SEG_KINDS = 6; /* the last two have no parameter */
    /// <summary>Parameters of machine code among the general segments: PAR_CODE and above. Only in hints and for context
    /// mixing. PAR_X86 + 1: 64-bit. PAR_ARM64 + position of the first instruction modulo 4.</summary>
    public const uint PAR_CODE = 65536, PAR_X86 = PAR_CODE, PAR_ARM64 = PAR_CODE | 4;

    public static uint Le32(ReadOnlySpan<byte> b, long i) => BinaryPrimitives.ReadUInt32LittleEndian(b.Slice((int)i, 4));
    public static uint Be32(ReadOnlySpan<byte> b, long i) => BinaryPrimitives.ReadUInt32BigEndian(b.Slice((int)i, 4));
    public static uint Le16(ReadOnlySpan<byte> b, long i) => BinaryPrimitives.ReadUInt16LittleEndian(b.Slice((int)i, 2));
    public static uint Be16(ReadOnlySpan<byte> b, long i) => BinaryPrimitives.ReadUInt16BigEndian(b.Slice((int)i, 2));

    /// <summary>Do the bytes at i equal t? False if there are not enough of them.</summary>
    public static bool At(ReadOnlySpan<byte> b, long i, ReadOnlySpan<byte> t) => i <= b.Length - t.Length && b.Slice((int)i, t.Length).SequenceEqual(t);

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    public static int Ilog2(uint v) => BitOperations.Log2(v); /* v >= 1 */

    /// <summary>The up to eight bytes before pos, most recent in the low byte.</summary>
    public static ulong Last8(byte* s, long pos)
    {
        ulong v = 0;
        for (int k = 1; k <= 8 && k <= pos; k++) v |= (ulong)s[pos - k] << (8 * (k - 1));
        return v;
    }
    /// <summary>Number of equal bytes at a and b. Reads at most max bytes of each.</summary>
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    public static int MatchLen(byte* a, byte* b, int max)
    {
        int l = 0;
        while (max - l >= 8)
        {
            ulong x = Unsafe.ReadUnaligned<ulong>(a + l) ^ Unsafe.ReadUnaligned<ulong>(b + l);
            if (x != 0) return l + ((BitConverter.IsLittleEndian ? BitOperations.TrailingZeroCount(x) : BitOperations.LeadingZeroCount(x)) >> 3);
            l += 8;
        }
        while (l < max && a[l] == b[l]) l++;
        return l;
    }

    // ---------- checksums ----------
    private static readonly uint[][] CrcTab = CrcInit();

    private static uint[][] CrcInit()
    {
        uint[][] tab = new uint[8][];
        tab[0] = new uint[256];
        for (uint i = 0; i < 256; i++)
        {
            uint v = i;
            for (int k = 0; k < 8; k++) v = (v & 1) != 0 ? v >> 1 ^ 0xEDB88320u : v >> 1;
            tab[0][i] = v;
        }
        for (int t = 1; t < 8; t++)
        {
            tab[t] = new uint[256];
            for (int i = 0; i < 256; i++) tab[t][i] = tab[t - 1][i] >> 8 ^ tab[0][tab[t - 1][i] & 255];
        }
        return tab;
    }
    public static uint Crc32(ReadOnlySpan<byte> b)
    {
        uint[] t0 = CrcTab[0], t1 = CrcTab[1], t2 = CrcTab[2], t3 = CrcTab[3], t4 = CrcTab[4], t5 = CrcTab[5], t6 = CrcTab[6], t7 = CrcTab[7];
        uint c = ~0u;
        for (; b.Length >= 8; b = b[8..])
        {
            uint x = c ^ BinaryPrimitives.ReadUInt32LittleEndian(b), y = BinaryPrimitives.ReadUInt32LittleEndian(b[4..]);
            c = t7[(byte)x] ^ t6[(byte)(x >> 8)] ^ t5[(byte)(x >> 16)] ^ t4[(byte)(x >> 24)] ^
                t3[(byte)y] ^ t2[(byte)(y >> 8)] ^ t1[(byte)(y >> 16)] ^ t0[(byte)(y >> 24)];
        }
        foreach (byte v in b) c = c >> 8 ^ t0[(byte)(c ^ v)];
        return ~c;
    }
    public static uint Adler32(ReadOnlySpan<byte> b)
    {
        uint a = 1, s = 0;
        while (!b.IsEmpty)
        {
            int e = Math.Min(5552, b.Length);
            foreach (byte v in b[..e]) { a += v; s += a; }
            a %= 65521;
            s %= 65521;
            b = b[e..];
        }
        return s << 16 | a;
    }

    private const ulong P1 = 0x9E3779B185EBCA87, P2 = 0xC2B2AE3D27D4EB4F, P3 = 0x165667B19E3779F9, P4 = 0x85EBCA77C2B2AE63, P5 = 0x27D4EB2F165667C5;

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static ulong XxRound(ulong a, ulong v) => BitOperations.RotateLeft(a + v * P2, 31) * P1;

    /// <summary>XXH64 with seed 0.</summary>
    public static ulong Xxh64(ReadOnlySpan<byte> b)
    {
        ulong n = (ulong)b.Length, h;
        if (b.Length >= 32)
        {
            ulong v0 = unchecked(P1 + P2), v1 = P2, v2 = 0, v3 = unchecked(0 - P1);
            for (; b.Length >= 32; b = b[32..])
            {
                v0 = XxRound(v0, BinaryPrimitives.ReadUInt64LittleEndian(b));
                v1 = XxRound(v1, BinaryPrimitives.ReadUInt64LittleEndian(b[8..]));
                v2 = XxRound(v2, BinaryPrimitives.ReadUInt64LittleEndian(b[16..]));
                v3 = XxRound(v3, BinaryPrimitives.ReadUInt64LittleEndian(b[24..]));
            }
            h = BitOperations.RotateLeft(v0, 1) + BitOperations.RotateLeft(v1, 7) + BitOperations.RotateLeft(v2, 12) + BitOperations.RotateLeft(v3, 18);
            h = (h ^ XxRound(0, v0)) * P1 + P4;
            h = (h ^ XxRound(0, v1)) * P1 + P4;
            h = (h ^ XxRound(0, v2)) * P1 + P4;
            h = (h ^ XxRound(0, v3)) * P1 + P4;
        }
        else h = P5;
        h += n;
        for (; b.Length >= 8; b = b[8..]) h = BitOperations.RotateLeft(h ^ XxRound(0, BinaryPrimitives.ReadUInt64LittleEndian(b)), 27) * P1 + P4;
        if (b.Length >= 4)
        {
            h = BitOperations.RotateLeft(h ^ BinaryPrimitives.ReadUInt32LittleEndian(b) * P1, 23) * P2 + P3;
            b = b[4..];
        }
        foreach (byte v in b) h = BitOperations.RotateLeft(h ^ v * P5, 11) * P1;
        h = (h ^ h >> 33) * P2;
        h = (h ^ h >> 29) * P3;
        return h ^ h >> 32;
    }
}

/// <summary>Numeric tables. Probabilities are 16 bit, P(bit = 1). The logistic domain ("stretch") is
/// ln(p / (1 - p)): 8 fraction bits for model inputs, 14 for mixer output. exp and ln are built from
/// + - * / only, so that every platform and every port computes the same entries.</summary>
internal static unsafe class Tables
{
    private static readonly Block Mem = new(4096 * sizeof(uint) + 4096 * sizeof(short) + 3074 * sizeof(ushort));

    /// <summary>-log2(p) in 1/65536 bit; 4096 entries.</summary>
    public static readonly uint* Cost = (uint*)Mem.P;
    /// <summary>4096 entries.</summary>
    public static readonly short* Stretch = (short*)(Mem.P + 4096 * sizeof(uint));
    /// <summary>3074 entries.</summary>
    public static readonly ushort* Squash = (ushort*)(Mem.P + 4096 * sizeof(uint) + 4096 * sizeof(short));

    public const int SQ_MAX = 12 * 16384 - 1;

    static Tables()
    {
        double ln2 = DetLn(2.0);
        for (int i = 0; i < 4096; i++)
        {
            double p = (i + 0.5) / 4096;
            Stretch[i] = (short)RoundD(DetLn(p / (1 - p)) * 256);
            Cost[i] = (uint)RoundD(-DetLn(p) / ln2 * 65536);
        }
        for (int i = 0; i < 3074; i++)
        {
            int v = RoundD(65536 / (1 + DetExp(-(i - 1536) / 128.0)));
            Squash[i] = (ushort)(v > 65535 ? 65535 : v);
        }
    }
    private static double DetExp(double x)
    {
        double y = x / 1024, r = 1;
        for (int k = 12; k > 0; k--) r = 1 + r * y / k;
        for (int k = 0; k < 10; k++) r *= r;
        return r;
    }
    private static double DetLn(double y)
    { /* Halley's method; |ln y| <= 10 converges well within 12 steps */
        double z = 0;
        for (int k = 0; k < 12; k++) { double e = DetExp(z); z += 2 * (y - e) / (y + e); }
        return z;
    }
    private static int RoundD(double v) => v < 0 ? -(int)(0.5 - v) : (int)(v + 0.5);

    /// <summary>p16: 0..65535.</summary>
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    public static int Stretch16(int p16) => Stretch[(uint)(ushort)p16 >> 4];

    /// <summary>x: 14 fraction bits; result 0..65535.</summary>
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    public static int Squash14(int x)
    {
        x = Math.Max(Math.Min(x, SQ_MAX), -SQ_MAX) + 12 * 16384;
        int i = x >> 7, f = x & 127;
        return (Squash[i] * (128 - f) + Squash[i + 1] * f) >> 7;
    }
}

/// <summary>Fixes the mode of the arithmetic coder at compile time, for hot loops.</summary>
internal interface IRcMode
{
    static abstract int Mode { get; }
}
internal readonly struct ModeEnc : IRcMode { public static int Mode => Rc.ENC; }
internal readonly struct ModeDec : IRcMode { public static int Mode => Rc.DEC; }

/// <summary>Binary arithmetic coder: encoder, decoder, or a dry run that only adds up the cost.</summary>
internal sealed unsafe class Rc
{
    public const int ENC = 0, DEC = 1, DRY = 2;

    private ulong _low, _range = ~0ul, _code;
    /// <summary>DRY: accumulated cost in 1/65536 bit.</summary>
    public ulong Cost;
    public readonly int Mode;
    public readonly Buf Out = new();
    private readonly byte[] _in = [];
    private long _ipos;
    private readonly long _iend;

    private Rc(int mode) => Mode = mode;
    private Rc(byte[] b, int start, int n) : this(DEC)
    {
        _in = b;
        _ipos = start;
        _iend = (long)start + n;
        _code = (ulong)Next32() << 32;
        _code |= Next32();
    }
    public static Rc StartEnc() => new(ENC);
    public static Rc StartDry() => new(DRY);
    public static Rc StartDec(byte[] b, int start, int n) => new(b, start, n);

    [MethodImpl(MethodImplOptions.NoInlining)]
    private uint Next32()
    {
        uint v = 0;
        if (_iend - _ipos >= 4)
        {
            v = BinaryPrimitives.ReadUInt32BigEndian(_in.AsSpan((int)_ipos));
            _ipos += 4;
            return v;
        }
        for (int i = 0; i < 4; i++)
        {
            v <<= 8;
            if (_ipos < _iend) v |= _in[_ipos];
            else if (_ipos >= _iend + 8) Env.Corrupt(); /* the encoder drops at most 4 zero bytes */
            _ipos++;
        }
        return v;
    }
    [MethodImpl(MethodImplOptions.NoInlining)]
    private void Carry()
    {
        int i = Out.N;
        while (i > 0 && ++Out.B[--i] == 0) { }
    }
    [MethodImpl(MethodImplOptions.NoInlining)]
    private void Flush32()
    {
        Out.Be32((uint)(_low >> 32));
        _low <<= 32;
        _range <<= 32;
    }
    public void Finish()
    {
        if (Mode != ENC) return;
        ulong v = _low + 0xffffffffu; /* any value in [low, low + range) will do */
        if (v < _low) Carry();
        Out.Be32((uint)(v >> 32));
        for (int k = 0; k < 4 && Out.N > 0 && Out.B[Out.N - 1] == 0; k++) Out.N--;
    }

    /// <summary>Cost of coding <paramref name="bit"/> in 1/65536 bit.</summary>
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    public static uint CostOf(uint p1, int bit) => Tables.Cost[Math.Min((bit != 0 ? p1 : 65536 - p1) >> 4, 4095u)];

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private int DecBit(uint p1)
    {
        ulong range = _range, code = _code, bound = (range >> 16) * p1;
        int bit;
        if (code < bound) { range = bound; bit = 1; }
        else { code -= bound; range -= bound; bit = 0; }
        if (range < 1ul << 32) { range <<= 32; code = code << 32 | Next32(); }
        _range = range;
        _code = code;
        return bit;
    }
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private void EncBit(uint p1, int bit)
    {
        ulong bound = (_range >> 16) * p1;
        if (bit != 0) _range = bound;
        else
        {
            _low += bound;
            _range -= bound;
            if (_low < bound) Carry();
        }
        if (_range < 1ul << 32) Flush32();
    }
    /// <summary>Codes one bit; p1 = P(bit = 1), 1..65535.</summary>
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    public int Bit(uint p1, int bit)
    {
        if (Mode == DEC) return DecBit(p1);
        if (Mode == DRY) Cost += CostOf(p1, bit);
        else EncBit(p1, bit);
        return bit;
    }
    /// <summary>Same, without branches that depend on the bit: for models whose bits are hard to guess.</summary>
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    public int BitEven(uint p1, int bit)
    {
        if (Mode == DRY) { Cost += CostOf(p1, bit); return bit; }
        ulong bound = (_range >> 16) * p1, rest = _range - bound;
        if (Mode == DEC) bit = _code < bound ? 1 : 0;
        ulong zero = (ulong)bit - 1, more = bound & zero;               /* zero: all ones if the bit is 0 */
        _range = bound ^ ((bound ^ rest) & zero);
        if (Mode == DEC)
        {
            _code -= more;
            if (_range < 1ul << 32) { _range <<= 32; _code = _code << 32 | Next32(); }
            return bit;
        }
        _low += more;
        if (_low < more) Carry();
        if (_range < 1ul << 32) Flush32();
        return bit;
    }
    /// <summary>Same, with the mode (ENC or DEC) known at compile time.</summary>
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    public int BitM<TMode>(uint p1, int bit) where TMode : struct, IRcMode
    {
        if (TMode.Mode == DEC) return DecBit(p1);
        EncBit(p1, bit);
        return bit;
    }
    /// <summary>n raw bits (at most 32), high first.</summary>
    public uint Bits(int n, uint v)
    {
        uint r = 0;
        for (int i = n - 1; i >= 0; i--) r = r << 1 | (uint)Bit(32768, (int)(v >> i & 1));
        return r;
    }
    public int Prob(ref Prob p, int bit)
    {
        uint p1 = Math.Min(Math.Max(((uint)p.Fast + p.Slow) >> 1, 32u), 65535u - 32);
        bit = Bit(p1, bit);
        if (bit != 0)
        {
            p.Fast = (ushort)(p.Fast + ((65535 - p.Fast) >> 5));
            p.Slow = (ushort)(p.Slow + ((65535 - p.Slow) >> 8));
        }
        else
        {
            p.Fast = (ushort)(p.Fast - (p.Fast >> 5));
            p.Slow = (ushort)(p.Slow - (p.Slow >> 8));
        }
        return bit;
    }
    public bool Prob(ref Prob p, bool bit) => Prob(ref p, bit ? 1 : 0) != 0;

    /// <summary>An n-bit number, most significant bit first; p has 1 &lt;&lt; nbits entries.</summary>
    public int Tree(Span<Prob> p, int nbits, int v)
    {
        int r = 1;
        for (int b = nbits - 1; b >= 0; b--) r = r * 2 + Prob(ref p[r], v >> b & 1);
        return r - (1 << nbits);
    }
    /// <summary>A number below 2^32 - 1 of unknown size: Elias-gamma style, adaptive.</summary>
    public uint Num(NumModel m, uint v)
    {
        uint u = v + 1, r = 1;
        int n = Common.Ilog2(u), i = 0;
        while (i < 31 && Prob(ref m.Len[i], n > i)) i++;
        for (int j = i - 1; j >= 0; j--)
        {
            int b = (int)(u >> j & 1);
            b = j == i - 1 ? Prob(ref m.Top[i], b) : Bit(32768, b);
            r = r * 2 + (uint)b;
        }
        return r - 1;
    }
}
