// Bit-level readers and writers for the formats Scheat takes apart (bits.h).
// Copyright (c) 2026 Taiizor. MIT License.
using System;
using System.Runtime.CompilerServices;
using static Scheat.Common;

namespace Scheat;

/// <summary>Reads bits, least significant first (deflate, GIF). Behind the end there are zeros.</summary>
internal ref struct BitR(ReadOnlySpan<byte> b)
{
    private readonly ReadOnlySpan<byte> _b = b;
    /// <summary>Position in bits.</summary>
    public long Pos;
    /// <summary>Set when more bits were taken than there are.</summary>
    public bool Bad;

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    public readonly uint Peek(int k)
    { /* k <= 16 */
        long i = Pos >> 3;
        uint v = i + 4 <= _b.Length ? Le32(_b, i) : Tail(i);
        return v >> (int)(Pos & 7) & ((1u << k) - 1);
    }
    private readonly uint Tail(long i)
    {
        uint v = 0;
        for (int j = 0; i + j < _b.Length; j++) v |= (uint)_b[(int)i + j] << (8 * j);
        return v;
    }
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    public uint Get(int k)
    {
        uint v = Peek(k);
        Pos += k;
        if (Pos > _b.Length * 8L) Bad = true;
        return v;
    }
}

/// <summary>Writes bits, least significant first.</summary>
internal sealed class BitW(Buf o)
{
    public readonly Buf Out = o;
    private ulong _acc;
    private int _n;                         /* bits waiting in _acc */

    public BitW() : this(new Buf()) { }

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    public void Put(uint v, int k)
    {        /* k <= 32, v < 2^k */
        _acc |= (ulong)v << _n;
        _n += k;
        while (_n >= 8) { Out.U8((uint)(_acc & 255)); _acc >>= 8; _n -= 8; }
    }
    public void Align() { if (_n != 0) Put(0, 8 - _n); }
}
