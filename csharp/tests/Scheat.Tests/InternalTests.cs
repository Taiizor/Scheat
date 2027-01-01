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
    public void SortedText()
    {
        Rng rng = new();
        foreach (int n in new[] { 1, 2, 3, 10, 1000, 2999, 40000, 150001 })
        {
            for (int kind = 0; kind < 5; kind++)
            {
                byte[] s = new byte[n];
                for (int i = 0; i < n; i++)
                    s[i] = (byte)(kind == 0 ? 7 : kind == 1 ? i % 3 : kind == 2 ? rng.Next(2) : kind == 3 ? rng.Next(256) : "abracadabra, simsalabim"[i % 23] ^ (rng.Next(40) == 0 ? 1 : 0));
                uint[] rows = new uint[Bwt.ROWS];
                byte[] sorted = Bwt.Sort(s, n, rows);
                if (n < 3000)
                {   /* the order of the suffixes, the slow way */
                    int[] all = new int[n + 1];
                    for (int i = 0; i <= n; i++) all[i] = i;
                    Array.Sort(all, (a, b) => s.AsSpan(a).SequenceCompareTo(s.AsSpan(b)));
                    int k = 0;
                    foreach (int i in all) if (i > 0) Assert.Equal(s[i - 1], sorted[k++]);
                }
                Rc c = Rc.StartEnc();
                fixed (byte* p = sorted) Bwt.Code(c, p, n);
                c.Finish();
                int[] list = new int[(n + Common.SEG - 1) / Common.SEG];
                for (int i = 0; i < list.Length; i++) list[i] = i;
                foreach (int threads in new[] { 1, 3, 8 })
                {
                    byte[] u = new byte[n];
                    fixed (byte* p = u) Bwt.Code(Rc.StartDec(c.Out.B, 0, c.Out.N), p, n);
                    Check.Equal(sorted, u, "coded");
                    Bwt.Restore(new Env(threads, default), u, list, 0, list.Length, n, rows);
                    Check.Equal(s, u, $"{n} bytes, kind {kind}, {threads} threads");
                }
            }
        }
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
