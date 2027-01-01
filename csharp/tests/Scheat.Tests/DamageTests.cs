// Copyright (c) 2026 Taiizor. MIT License.
using System;
using Xunit;

namespace Scheat.Tests;

/// <summary>Damaged archives must be refused - never crash, hang or return wrong data.</summary>
public class DamageTests
{
    [Theory]
    [InlineData("office.zip"), InlineData("document.pdf"), InlineData("mixed.bin"), InlineData("photo_prog.jpg"), InlineData("chart.gif")]
    [InlineData("stereo24.wav"), InlineData("program.exe"), InlineData("mail.eml"), InlineData("photo_rgba.png"), InlineData("photo.bmp")]
    [InlineData("machine.bin"), InlineData("opcodes.bin"), InlineData("arm64.bin"), InlineData("copies.gz")]
    public void DamagedArchives(string name)
    {
        byte[] data = TestData.Sample(name);
        ScheatDecompressOptions limits = new() { Threads = 2, MaxOutput = data.Length * 4L + 1000 };
        Rng rng = new();
        for (int level = 1; level <= 7; level += 3)
        {
            byte[] c = ScheatCodec.Compress(data, new ScheatOptions { Level = level, Threads = 2 });
            for (int r = 0; r < (name == "copies.gz" ? 5 : level < 6 ? 25 : 10); r++) /* copies.gz expands a lot */
            {
                byte[] t = (byte[])c.Clone();
                if (r % 5 == 0) t = t[..rng.Next(c.Length)];
                else for (int f = r % 3; f >= 0; f--) t[rng.Next(r % 2 != 0 ? Math.Min(c.Length, 300) : c.Length)] ^= (byte)(1u << rng.Next(8));
                bool same = t.AsSpan().SequenceEqual(c);
                byte[]? d = Check.Decompress(t, limits);
                Assert.True(d != null || !same, "good data refused");
                if (d != null) Check.Equal(data, d, $"{name}, level {level}, round {r}: undetected damage");
            }
        }
    }

    /// <summary>The side information of layer 5 is short: hit it, not the data.</summary>
    [Fact]
    public void DamagedCopies()
    {
        byte[] c = TestData.Load("extra", "copies.scheat"), good = ScheatCodec.Decompress(c);
        Rng rng = new();
        for (int r = 0; r < 300; r++)
        {
            int at = rng.Next(900);
            byte bit = (byte)(1u << rng.Next(8));
            c[at] ^= bit;
            byte[]? d = Check.Decompress(c, Check.Threads(1));
            if (d != null) Check.Equal(good, d, $"round {r}: undetected damage");
            c[at] ^= bit;
        }
    }

    /// <summary>The checksums hide most damage from the decoders. Repairing the one of the header lets them see it.</summary>
    [Theory]
    [InlineData("office.zip"), InlineData("photo_prog.jpg"), InlineData("photo.jpg"), InlineData("chart.gif"), InlineData("stereo24.wav"), InlineData("mail.eml"), InlineData("photo_rgba.png"), InlineData("image16.raw"), InlineData("machine.bin"), InlineData("opcodes.bin"), InlineData("arm64.bin")]
    public void DamagedHeadersWithValidChecksums(string name)
    {
        byte[] data = TestData.Sample(name);
        ScheatDecompressOptions limits = new() { Threads = 1, MaxOutput = data.Length * 4L + 1000, MaxMemory = 1 << 28 };
        Rng rng = new(12345);
        foreach (int level in (int[])[3, 6])
        {
            byte[] c = ScheatCodec.Compress(data, new ScheatOptions { Level = level, Threads = 2 });
            Assert.Equal(ScheatErrorCode.None, Frame.GetHeader(c, out Header h));
            for (int r = 0; r < (level < 6 ? 60 : 25); r++)
            {
                byte[] t = (byte[])c.Clone();
                t[h.Size + rng.Next(Math.Min(60, c.Length - h.Size))] ^= (byte)(1u << rng.Next(8));
                if (r % 3 == 0) t[4 + rng.Next(h.Size - 6)] ^= (byte)(1u << rng.Next(8));
                ulong x = Common.Xxh64(t.AsSpan(0, h.Size - 2));
                t[h.Size - 2] = (byte)x;
                t[h.Size - 1] = (byte)(x >> 8);
                byte[]? d = Check.Decompress(t, limits);
                if (d != null) Check.Equal(data, d, $"{name}, level {level}, round {r}: undetected damage");
            }
        }
    }

    /// <summary>Arbitrary garbage behind a valid start.</summary>
    [Theory, InlineData(false), InlineData(true)]
    public void Garbage(bool validHeader)
    {
        Rng rng = new();
        ScheatDecompressOptions limits = new() { Threads = 1, MaxOutput = 1 << 20 };
        for (int r = 0; r < 3000; r++)
        {
            byte[] g = new byte[400];
            for (int i = 0; i < g.Length; i++) g[i] = (byte)rng.Next();
            "SCHT\x17"u8.CopyTo(g);
            g[5] = (byte)(rng.Next() & 15);
            if (validHeader)
            { /* content below 16 KB, body as long as the data, 1 GB of memory */
                g[5] &= 13;
                g[6] |= 128; g[7] &= 127;
                int body = g.Length - 14;
                g[8] = (byte)(body & 127 | 128); g[9] = (byte)(body >> 7);
                g[10] = 128; g[11] = 8;
                ulong x = Common.Xxh64(g.AsSpan(0, 12));
                g[12] = (byte)x; g[13] = (byte)(x >> 8);
            }
            Assert.Null(Check.Decompress(g, limits));
        }
    }

    /// <summary>Crafted: 5 KB whose PNG would be rebuilt into a gigabyte although the frame holds 60 MB, and streams that
    /// cost far more time than their size suggests.</summary>
    [Theory]
    [InlineData("oversized", 1), InlineData("oversized", 4), InlineData("slow_gif", 1), InlineData("slow_jpeg", 1)]
    public void CraftedStream(string name, int threads)
    {
        byte[] bad = TestData.Load("extra", name + ".scheat");
        Assert.Equal(ScheatErrorCode.Corrupt, Check.ErrorOf(() => ScheatCodec.Decompress(bad, Check.Threads(threads))));
    }

    [Fact]
    public void EveryTruncationIsDetected()
    {
        byte[] c = ScheatCodec.Compress(TestData.Sample("page.html"));
        for (int n = 0; n < c.Length; n++) Assert.Equal(ScheatErrorCode.Truncated, Check.ErrorOf(() => ScheatCodec.Decompress(c.AsSpan(0, n))));
    }
}
