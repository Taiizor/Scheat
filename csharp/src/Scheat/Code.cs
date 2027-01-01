// Machine code: where an address follows in x86 code, and the contexts that predict x86 and ARM64 code for the
// mixing model (code.h, mix_code.inc).
// Copyright (c) 2026 Taiizor. MIT License.
using System;
using System.Runtime.CompilerServices;

namespace Scheat;

/// <summary>A light x86 parser: what does the next byte of the code mean? It does not know all instructions; after a
/// mistake it is soon back on track.</summary>
internal sealed unsafe class X86Code
{
    private enum State : byte { Opcode, Map1, Map23, Vex, ModRm, Sib, Offset, Number }
    private const byte MODRM = 128;             /* a ModRM byte follows */
    private const byte OPERAND = 5;             /* 4 bytes, or 2 after the prefix 0x66 */

    /// <summary>Opcodes that are often followed by a ModRM byte and an address. 1: one-byte opcodes, 2: after 0x0f.</summary>
    private static readonly byte[] Address = MakeAddress();
    /// <summary>What follows an opcode, and one after 0x0f: MODRM, and the number of bytes at the end.</summary>
    private static readonly byte[] One = MakeOne(), Two = MakeTwo();

    private static byte[] MakeAddress()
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
    private static byte[] MakeOne()
    {
        byte[] t = new byte[256];
        for (int i = 0; i < 256; i++)
        {
            t[i] = i switch
            {
                < 0x40 => (i & 7) switch { < 4 => MODRM, 4 => 1, 5 => OPERAND, _ => 0 },
                0x62 or 0x63 or (>= 0x84 and < 0x90) or (>= 0xd0 and < 0xd4) or (>= 0xd8 and < 0xe0) or 0xf6 or 0xf7 or 0xfe or 0xff => MODRM,
                0x6b or 0x80 or 0x82 or 0x83 or 0xc0 or 0xc1 or 0xc6 => MODRM | 1,
                0x69 or 0x81 or 0xc7 => MODRM | OPERAND,
                0x68 or 0xa9 or (>= 0xb8 and < 0xc0) => OPERAND,
                0x6a or (>= 0x70 and < 0x80) or 0xa8 or (>= 0xb0 and < 0xb8) or 0xcd or (>= 0xe0 and < 0xe8) or 0xeb => 1,
                >= 0xa0 and < 0xa4 => 4,
                0xc2 => 2,
                0xc8 => 3,
                _ => 0,
            };
        }
        return t;
    }
    private static byte[] MakeTwo()
    {
        byte[] t = new byte[256];
        for (int i = 0; i < 256; i++)
        {
            t[i] = i switch
            {
                (>= 0x05 and <= 0x09) or 0x0b or (>= 0x30 and <= 0x35) or 0x77 or (>= 0x80 and < 0x90) or (>= 0xa0 and <= 0xa2) or (>= 0xa8 and <= 0xaa) or (>= 0xc8 and < 0xd0) => 0,
                (>= 0x70 and <= 0x73) or 0xa4 or 0xac or 0xba or 0xc2 or (>= 0xc4 and <= 0xc6) => MODRM | 1,
                _ => MODRM,
            };
        }
        return t;
    }
    /// <summary>Is the ModRM byte x, which comes after q and p, followed by an address (in 64-bit code)?</summary>
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    public static bool HasAddress(int q, int p, int x) => (x & 0xc7) == 5 && (Address[p] & (q == 0x0f ? 3 : 1)) != 0;

    /* this and the last four instructions: map << 24 | opcode << 16 | ModRM << 8 | prefixes */
    private uint _i0, _i1, _i2, _i3, _i4;
    private uint _hash;                         /* of the bytes of this instruction so far */
    private State _state;
    private uint _left, _number;                /* bytes left of this part; bytes of the number at the end */

    /// <summary>ModRM, SIB and offset are complete.</summary>
    private void Rest()
    {
        _left = _number;
        _state = State.Number;
        if (_left != 0) return;
        _i4 = _i3;
        _i3 = _i2;
        _i2 = _i1;
        _i1 = _i0;
        _i0 = _hash = 0;
        _state = State.Opcode;
    }
    private void Offset()
    {
        if (_left != 0) _state = State.Offset;
        else Rest();
    }
    private void Opcode(uint b, uint follows)
    {
        _i0 |= b << 16;
        _number = follows & 7;
        if (_number == OPERAND) _number = (_i0 & 1) != 0 ? 2u : 4;
        if ((follows & MODRM) != 0) _state = State.ModRm;
        else Rest();
    }
    /// <summary>b: the next byte, which comes after q and p.</summary>
    public void Next(uint q, uint p, uint b, bool x64)
    {
        _hash = (_hash + b + 1) * 0x2F0B4C47u;
        uint insn = _i0;
        switch (_state)
        {
            case State.Opcode:
                if (b == 0x66) _i0 |= 1;
                else if (b is 0xf2 or 0xf3) _i0 |= b == 0xf2 ? 2u : 4;
                else if (b is 0xf0 or 0x2e or 0x3e or 0x26 or 0x36 or 0x64 or 0x65) { }
                else if (x64 && (b & 0xf0) == 0x40) _i0 = (insn & 7) | (b & 15) << 3 | 128; /* REX */
                else if (b == 0x0f) _state = State.Map1;
                else if (x64 && (b is 0xc4 or 0xc5)) { _state = State.Vex; _left = 0xc6 - b; }
                else
                {
                    Opcode(b, One[b]);
                    if (x64 && (b is >= 0xb8 and < 0xc0) && (insn & 64) != 0) _left = 8; /* the only long number */
                }
                break;
            case State.Vex:
                if (--_left != 0) break;
                _i0 |= 4u << 24;
                _state = State.Map1;
                break;
            case State.Map1:
                if (insn >> 24 != 0) Opcode(b, (uint)Two[b] | MODRM);
                else if (b is 0x38 or 0x3a) { _i0 |= (b == 0x38 ? 2u : 3) << 24; _state = State.Map23; }
                else { _i0 |= 1u << 24; Opcode(b, Two[b]); }
                break;
            case State.Map23:
                Opcode(b, MODRM | (insn >> 24 == 3 ? 1u : 0));
                break;
            case State.ModRm:
                uint mod = b >> 6, rm = b & 7;
                _i0 |= b << 8;
                if (insn >> 17 == 0xf6 >> 1 && (b >> 4 & 3) == 0) _number = (insn >> 16 & 1) == 0 ? 1u : (insn & 1) != 0 ? 2u : 4; /* TEST */
                _left = mod == 1 ? 1u : mod == 2 ? 4u : 0;
                if (mod == 0 && rm == 5) _left = x64 && HasAddress((int)q, (int)p, (int)b) ? 0u : 4; /* 0: it was removed */
                if (mod != 3 && rm == 4) _state = State.Sib;
                else Offset();
                break;
            case State.Sib:
                if ((insn & 0xc000) == 0 && (b & 7) == 5) _left = 4;
                Offset();
                break;
            case State.Offset:
                _left--;
                Offset();
                break;
            default:
                if (--_left != 0) break;
                _number = 0;
                Rest();
                break;
        }
    }

    /// <summary>Fills in the contexts of the set `full`. Returns the selector of the network.</summary>
    public uint Contexts(uint* h, int full, ulong c8)
    {
        uint c4 = (uint)c8, c1 = c4 & 255, part = (uint)_state | (_state >= State.Offset ? _left << 3 : 0);
        uint k = (_hash + 1) * CodeHash.F + part * CodeHash.A, kop = ((_i0 >> 8) + 1) * CodeHash.E + part * CodeHash.B;
        uint x33 = CodeHash.Of(k, ((_i1 >> 16) * CodeHash.B ^ _i2 >> 16) * CodeHash.C ^ _i3 >> 16 ^ (_i4 >> 16) * CodeHash.D, 34);
        uint x27 = CodeHash.Of(part, c1, 28), x17 = (c4 & 0xffff00) * CodeHash.A + 1, x1 = CodeHash.Of(k, _i1 >> 16, 2), x22 = CodeHash.Of(kop, _i1, 23);
        if (full != 0)
        {
            h[0] = (c4 >> 16) * CodeHash.C + 4;
            h[1] = x33;
            h[2] = CodeHash.Of(part, c4 & 0xffff, 26);
            h[3] = x27;
            h[4] = CodeHash.Of(k, _i2, 8);
            h[5] = x1;
            h[6] = x22;
            h[7] = CodeHash.Of(k, _i1 * CodeHash.B ^ _i2, 5);
            h[8] = x17;
            h[9] = k;
            if (full == 2)
            {
                h[10] = CodeHash.Of(kop, c4 & 0xffff, 33);
                h[11] = Mix.Order(c8, 2);
                h[12] = Mix.Order(c8, 8);
                h[13] = CodeHash.Of(k, _i1 & 0xff00, 29);
            }
        }
        else { h[0] = x33; h[1] = x27; h[2] = x17; h[3] = x1; h[4] = k; h[5] = x22; }
        return (uint)_state << 5 | c1 >> 3;
    }
}

internal static class CodeHash
{
    public const uint A = 0x2F0B4C47, B = 0x3D4D51CB, C = 0x2C9277B5, D = 0x6F4F2A35, E = 0x85EBCA6B, F = 0x9E3779B1;

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    public static uint Of(uint key, uint x, uint i) => (key ^ (x + i * 0x1000193u) * E) * D + i;
}

/// <summary>ARM64 code with the opcodes first: the last four instructions, and for every opcode the last two.</summary>
internal sealed unsafe class Arm64Code
{
    private uint _w1, _w2, _w3, _w4;
    private readonly uint[] _same = new uint[256], _same2 = new uint[256];

    /// <summary>The last four bytes were an instruction.</summary>
    public void Next(uint c4)
    {
        _w4 = _w3;
        _w3 = _w2;
        _w2 = _w1;
        _w1 = c4;
        _same2[c4 >> 24] = _same[c4 >> 24];
        _same[c4 >> 24] = c4;
    }
    /// <summary>j: position in the instruction. Returns the selector of the network; near: that of the first probability
    /// map.</summary>
    public uint Contexts(uint* h, int full, uint c4, int j, out uint near)
    {
        uint now = c4 & ((1u << (8 * j)) - 1), w1 = _w1, w2 = _w2, op1 = w1 >> 24, op = 256, same = 0, same2 = 0; /* now: this instruction so far */
        int sh = 24 - 8 * j;
        near = op1;
        if (j > 0)
        {
            near = op = now >> (8 * (j - 1));
            same = _same[op];
            same2 = _same2[op];
        }
        uint k = (now + 1) * CodeHash.F + (uint)j * CodeHash.A, kop = (op + 1) * CodeHash.E + (uint)j * CodeHash.A;
        uint x8 = CodeHash.Of(k, op1 << 8 | (w1 & 31), 9), x17 = CodeHash.Of(k, op1 << 24 | (w2 >> 24) << 16 | (_w3 >> 24) << 8 | _w4 >> 24, 18);
        uint x19 = CodeHash.Of(kop, w1, 20), x22 = CodeHash.Of(kop, same >> sh & 255, 23), x24 = CodeHash.Of(kop, (w1 >> sh & 255) << 8 | (w2 >> sh & 255), 25);
        if (full != 0)
        {
            h[0] = CodeHash.Of(0, (c4 & 255) | (uint)j << 8, 35);
            h[1] = CodeHash.Of(k, (w1 >> 21) << 11 | w2 >> 21, 13);
            h[2] = x24;
            h[3] = x8;
            h[4] = x19;
            h[5] = x17;
            h[6] = CodeHash.Of(k, same2 * CodeHash.B ^ same, 38);
            h[7] = k;
            h[8] = CodeHash.Of(kop, (w1 & 31) << 5 | (w2 & 31), 21);
            h[9] = x22;
            if (full == 2)
            {
                h[10] = CodeHash.Of(kop, (w1 & 0x3ff) | op1 << 16, 22);
                h[11] = CodeHash.Of(kop, (same >> sh & 255) << 8 | (same2 >> sh & 255), 24);
                h[12] = CodeHash.Of(k, w2, 10);
                h[13] = CodeHash.Of(k, w1 & 0xffe0001f, 12);
            }
        }
        else { h[0] = x22; h[1] = x19; h[2] = x8; h[3] = x17; h[4] = k; h[5] = x24; }
        return (uint)j << 6 | near >> 2;
    }
}
