// Copyright (c) 2026 Taiizor. MIT License.
using System;
using System.Text;
using Xunit;

namespace Scheat.Tests;

public class ApiTests
{
    private static readonly byte[] Message = Encoding.ASCII.GetBytes("The quick brown fox jumps over the lazy dog. The quick brown fox jumps over the lazy dog again.");
    private static readonly byte[] Packed = ScheatCodec.Compress(Message);

    [Fact]
    public void FrameInfo()
    {
        Assert.True(ScheatCodec.TryGetFrameInfo(Packed, out ScheatFrameInfo info));
        Assert.Equal(Message.Length, info.ContentSize);
        Assert.Equal(Packed.Length, info.FrameSize);
        Assert.Equal(ScheatCodec.DefaultLevel, info.Level);
        Assert.False(info.IsArchive);
        for (int n = 0; n < 11; n++) Assert.False(ScheatCodec.TryGetFrameInfo(Packed.AsSpan(0, n), out _));
        Assert.False(ScheatCodec.TryGetFrameInfo("PK\x3\x4abcdefgh"u8, out _));
        Assert.True(ScheatCodec.TryGetFrameInfo(ScheatCodec.Compress(TestData.Sample("english.txt")), out info));
        Assert.True(info.Memory > 60000);
    }

    [Fact]
    public void Errors()
    {
        Assert.Equal(ScheatErrorCode.Format, Check.ErrorOf(() => ScheatCodec.Decompress(Message)));
        Assert.Equal(ScheatErrorCode.Truncated, Check.ErrorOf(() => ScheatCodec.Decompress([])));
        Assert.Equal(ScheatErrorCode.Format, Check.ErrorOf(() => ScheatCodec.Decompress([.. Packed, 1, 2, 3])));
        byte[] v = (byte[])Packed.Clone();
        v[4] += 0x10; /* an unknown format version must be refused clearly */
        Assert.Equal(ScheatErrorCode.Version, Check.ErrorOf(() => ScheatCodec.Decompress(v)));
        v = (byte[])Packed.Clone();
        v[^1] ^= 1;
        Assert.Equal(ScheatErrorCode.Checksum, Check.ErrorOf(() => ScheatCodec.Decompress(v)));
        foreach (ScheatErrorCode code in Enum.GetValues<ScheatErrorCode>()) Assert.True(new ScheatException(code).Message.Length > 10);
    }

    [Fact]
    public void Options()
    {
        ScheatOptions o = new();
        Assert.Equal(5, o.Level);
        Assert.True(o.Recompress);
        Assert.Throws<ArgumentOutOfRangeException>(() => o.Level = 10);
        Assert.Throws<ArgumentOutOfRangeException>(() => o.Level = -1);
        Assert.Throws<ArgumentOutOfRangeException>(() => o.Threads = -1);
        Assert.Throws<ArgumentOutOfRangeException>(() => o.FrameSize = ScheatCodec.MaxFrameSize + 1);
        ScheatDecompressOptions d = new();
        Assert.Throws<ArgumentOutOfRangeException>(() => d.Threads = -1);
        Assert.Throws<ArgumentOutOfRangeException>(() => d.MaxOutput = -1);
        Assert.Throws<ArgumentOutOfRangeException>(() => d.MaxMemory = -1);
        Assert.Throws<ArgumentOutOfRangeException>(() => ScheatCodec.GetDefaultFrameSize(10));
        Assert.Equal(128 << 20, ScheatCodec.GetDefaultFrameSize(7));
    }

    [Fact]
    public void EmptyAndConcatenated()
    {
        byte[] empty = ScheatCodec.Compress([]);
        Assert.Empty(ScheatCodec.Decompress(empty));
        Check.Equal([.. Message, .. Message], ScheatCodec.Decompress([.. Packed, .. empty, .. Packed]), "concatenated frames");
    }

    [Fact]
    public void TheInputIsNotChanged()
    {
        byte[] data = TestData.Sample("program.exe"), copy = (byte[])data.Clone();
        ScheatCodec.Compress(data);
        Check.Equal(copy, data, "input");
    }
}
