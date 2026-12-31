// Copyright (c) 2026 Taiizor. MIT License.
using System;
using System.Text;
using Xunit;

namespace Scheat.Tests;

/// <summary>Parts whose vectorised form must agree with the plain one, bit for bit.</summary>
public unsafe class InternalTests
{
    [Fact]
    public void PredictorIsTheSameWithAndWithoutVectors()
    {
        Block ma = new(Rls.SIZE), mb = new(Rls.SIZE);
        Rls* a = (Rls*)ma.P, b = (Rls*)mb.P;
        Rng rng = new();
        for (int n = 1; n <= Rls.MAX; n++)
        {
            Rls.Init(a, n);
            Rls.Init(b, n);
            for (int round = 0; round < 400; round++)
            {
                double scale = round < 300 ? 1 : 1e4; /* provokes a restart */
                for (int i = 0; i < n; i++) a->H[i] = b->H[i] = (rng.Next(511) - 255) * scale;
                double p = Rls.Predict(a), q = Rls.Predict(b);
                Assert.Equal(BitConverter.DoubleToInt64Bits(p), BitConverter.DoubleToInt64Bits(q));
                double err = rng.Next(256) - p;
                Rls.UpdateScalar(a, err);
                Rls.UpdateVector(b, err);
                for (int i = 0; i < n; i++)
                {
                    Assert.Equal(BitConverter.DoubleToInt64Bits(a->W[i]), BitConverter.DoubleToInt64Bits(b->W[i]));
                    for (int j = 0; j < n; j++) Assert.Equal(BitConverter.DoubleToInt64Bits(a->P[i * Rls.MAX + j]), BitConverter.DoubleToInt64Bits(b->P[i * Rls.MAX + j]));
                }
            }
        }
        GC.KeepAlive(ma);
        GC.KeepAlive(mb);
    }

    [Fact]
    public void Checksums()
    {
        byte[] t = Encoding.ASCII.GetBytes("123456789");
        Assert.Equal(0xCBF43926u, Common.Crc32(t));
        Assert.Equal(0x091E01DEu, Common.Adler32(t));
        Rng rng = new();
        byte[] b = new byte[200];
        for (int i = 0; i < b.Length; i++) b[i] = (byte)rng.Next();
        for (int n = 0; n <= b.Length; n++) Assert.Equal(Check.Hash(b.AsSpan(0, n)), Common.Xxh64(b.AsSpan(0, n)).ToString("x16", null));
    }

    [Fact]
    public void MatchLength()
    {
        byte[] x = new byte[64], y = new byte[64];
        fixed (byte* a = x, b = y)
        {
            for (int max = 0; max <= 64; max++)
                for (int at = 0; at < 64; at++)
                {
                    b[at] = 1;
                    Assert.Equal(Math.Min(at, max), Common.MatchLen(a, b, max));
                    b[at] = 0;
                }
        }
    }
}
