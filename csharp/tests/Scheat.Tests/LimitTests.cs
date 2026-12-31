// Copyright (c) 2026 Taiizor. MIT License.
using System;
using Xunit;

namespace Scheat.Tests;

public class LimitTests
{
    private static readonly byte[] English = TestData.Sample("english.txt");
    private static readonly byte[] Packed = ScheatCodec.Compress(English, new ScheatOptions { Level = 7, Threads = 1 });

    [Fact]
    public void OutputAndMemory()
    {
        Assert.Equal(ScheatErrorCode.Limit, Check.ErrorOf(() => ScheatCodec.Decompress(Packed, new ScheatDecompressOptions { MaxOutput = English.Length - 1 })));
        Assert.Equal(ScheatErrorCode.Limit, Check.ErrorOf(() => ScheatCodec.Decompress(Packed, new ScheatDecompressOptions { MaxOutput = English.Length, MaxMemory = 1 << 20 })));
        Check.Equal(English, ScheatCodec.Decompress(Packed, new ScheatDecompressOptions { MaxOutput = English.Length, MaxMemory = 1 << 30 }), "within the limits");
        /* the limit is for all frames together */
        byte[] two = [.. Packed, .. Packed];
        Assert.Equal(ScheatErrorCode.Limit, Check.ErrorOf(() => ScheatCodec.Decompress(two, new ScheatDecompressOptions { MaxOutput = 2 * English.Length - 1 })));
        Assert.Equal(2 * English.Length, ScheatCodec.Decompress(two, new ScheatDecompressOptions { MaxOutput = 2 * English.Length }).Length);
    }

    /// <summary>Replaces the memory figure in the header and repairs the header check.</summary>
    private static byte[] WithMemory(ReadOnlySpan<byte> figure)
    {
        Assert.Equal(ScheatErrorCode.None, Frame.GetHeader(Packed, out Header h));
        int at = h.Size - 2;
        while (Packed[at - 2] >= 128) at--;
        Buf b = new();
        b.Put(Packed.AsSpan(0, at - 1));
        b.Put(figure);
        ulong x = Common.Xxh64(b.Span);
        b.U8((uint)x & 255);
        b.U8((uint)(x >> 8) & 255);
        b.Put(Packed.AsSpan(h.Size));
        return b.Span.ToArray();
    }
    [Fact]
    public void TheMemoryFigureCannotLie()
    {
        Assert.True(ScheatCodec.TryGetFrameInfo(Packed, out ScheatFrameInfo info));
        Check.Equal(English, ScheatCodec.Decompress(WithMemory([(byte)(info.Memory >> 20)])), "unchanged");
        Assert.Equal(ScheatErrorCode.Corrupt, Check.ErrorOf(() => ScheatCodec.Decompress(WithMemory([(byte)((info.Memory >> 20) - 1)]))));
        /* 2^44 MiB: must not wrap around and slip through */
        byte[] huge = WithMemory([128, 128, 128, 128, 128, 128, 4]);
        Assert.Equal(ScheatErrorCode.Corrupt, Check.ErrorOf(() => ScheatCodec.Decompress(WithMemory([129, 128, 4])))); /* 65537 MiB */
        Assert.False(ScheatCodec.TryGetFrameInfo(huge, out _));
        Assert.Equal(ScheatErrorCode.Corrupt, Check.ErrorOf(() => ScheatCodec.Decompress(huge, new ScheatDecompressOptions { MaxMemory = 1 << 20 })));
    }

    /// <summary>50 KB that unpack to 100 MB in two layers: the encoder must respect the decoder's limits.</summary>
    [Fact]
    public void NestedArchive() => Check.RoundTrip(TestData.Load("extra", "nested.gz"), new ScheatOptions { Level = 2 }, "nested.gz");

    [Fact]
    public void SmallFrames()
    {
        byte[] data = TestData.Sample("mixed.bin"), c = Check.RoundTrip(data, new ScheatOptions { Level = 7, FrameSize = 65536 }, "64 KB frames");
        int frames = 0;
        for (ReadOnlySpan<byte> b = c; !b.IsEmpty; frames++)
        {
            Assert.True(ScheatCodec.TryGetFrameInfo(b, out ScheatFrameInfo info));
            b = b[(int)info.FrameSize..];
        }
        Assert.Equal((data.Length + 65535) / 65536, frames);
        Check.Equal(c, ScheatCodec.Compress(data, new ScheatOptions { Level = 7, FrameSize = 1 }), "the smallest frame size is 64 KB");
    }

    /// <summary>Equal lines from the base64 alphabet (here: DNA) used to take quadratic time.</summary>
    [Fact(Timeout = 60000)]
    public async System.Threading.Tasks.Task LinesThatLookLikeBase64()
    {
        Rng rng = new();
        byte[] b = new byte[3_000_000];
        for (int i = 0; i < b.Length; i++) b[i] = i % 61 == 60 ? (byte)'\n' : "ACGT"u8[rng.Next(4)];
        await System.Threading.Tasks.Task.Run(() => Check.RoundTrip(b, new ScheatOptions { Level = 2 }, "DNA"), TestContext.Current.CancellationToken);
    }
}
