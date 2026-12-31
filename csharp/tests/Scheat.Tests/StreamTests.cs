// Copyright (c) 2026 Taiizor. MIT License.
using System;
using System.IO;
using System.Threading;
using System.Threading.Tasks;
using Xunit;

namespace Scheat.Tests;

public class StreamTests
{
    /// <summary>A stream like a slow network connection: can only be read forward, a few bytes at a time.</summary>
    private sealed class Trickle(byte[] data) : Stream
    {
        private int _pos;
        private uint _step = 1;
        private int Take(Span<byte> to)
        {
            _step = _step * 7 % 4099;
            int n = Math.Min(Math.Min(to.Length, (int)_step), data.Length - _pos);
            data.AsSpan(_pos, n).CopyTo(to);
            _pos += n;
            return n;
        }
        public int Position1 => _pos;
        public override int Read(byte[] buffer, int offset, int count) => Take(buffer.AsSpan(offset, count));
        public override int Read(Span<byte> buffer) => Take(buffer);
        public override async ValueTask<int> ReadAsync(Memory<byte> buffer, CancellationToken cancellationToken = default)
        {
            await Task.Yield();
            return Take(buffer.Span);
        }
        public override bool CanRead => true;
        public override bool CanSeek => false;
        public override bool CanWrite => false;
        public override long Length => throw new NotSupportedException();
        public override long Position { get => throw new NotSupportedException(); set => throw new NotSupportedException(); }
        public override void Flush() { }
        public override long Seek(long offset, SeekOrigin origin) => throw new NotSupportedException();
        public override void SetLength(long value) => throw new NotSupportedException();
        public override void Write(byte[] buffer, int offset, int count) => throw new NotSupportedException();
    }
    private static CancellationToken Cancel => TestContext.Current.CancellationToken;

    [Theory, InlineData("mixed.bin", 65536), InlineData("mixed.bin", 0), InlineData("empty.bin", 0), InlineData("one.bin", 0), InlineData("zeros.bin", 70000)]
    public async Task SameAsInMemory(string name, int frameSize)
    {
        byte[] data = TestData.Sample(name);
        ScheatOptions options = new() { Level = 3, FrameSize = frameSize, Threads = 2 };
        byte[] expected = ScheatCodec.Compress(data, options);

        MemoryStream a = new(), b = new(), c = new(), d = new();
        ScheatCodec.Compress(new Trickle(data), a, options);
        Check.Equal(expected, a.ToArray(), "Compress");
        await ScheatCodec.CompressAsync(new Trickle(data), b, options, Cancel);
        Check.Equal(expected, b.ToArray(), "CompressAsync");
        ScheatCodec.Decompress(new Trickle(expected), c, Check.Threads(2));
        Check.Equal(data, c.ToArray(), "Decompress");
        await ScheatCodec.DecompressAsync(new Trickle(expected), d, Check.Threads(2), Cancel);
        Check.Equal(data, d.ToArray(), "DecompressAsync");
        a.WriteByte(1); /* the streams are still open */
        d.WriteByte(1);
    }

    [Fact]
    public async Task DamagedStreams()
    {
        byte[] data = TestData.Sample("page.html"), good = ScheatCodec.Compress(data);
        async Task Expect(ScheatErrorCode code, int written, byte[] bad, ScheatDecompressOptions? options = null)
        {
            MemoryStream a = new(), b = new();
            Assert.Equal(code, Check.ErrorOf(() => ScheatCodec.Decompress(new Trickle(bad), a, options)));
            Assert.Equal(code, (await Assert.ThrowsAsync<ScheatException>(() => ScheatCodec.DecompressAsync(new Trickle(bad), b, options, Cancel))).ErrorCode);
            Assert.Equal(written, a.Length);
            Assert.Equal(written, b.Length);
        }
        await Expect(ScheatErrorCode.Truncated, 0, []);
        await Expect(ScheatErrorCode.Format, 0, data);
        await Expect(ScheatErrorCode.Format, 0, [1, 2, 3]);
        await Expect(ScheatErrorCode.Truncated, 0, good[..5]);
        await Expect(ScheatErrorCode.Truncated, 0, good[..^1]);
        await Expect(ScheatErrorCode.Truncated, data.Length, [.. good, .. good[..^1]]);
        await Expect(ScheatErrorCode.Format, data.Length, [.. good, .. new byte[100]]);
        await Expect(ScheatErrorCode.Limit, data.Length, [.. good, .. good], new ScheatDecompressOptions { MaxOutput = 2 * data.Length - 1 });
        await Expect(ScheatErrorCode.Limit, 0, good, new ScheatDecompressOptions { MaxMemory = 1 });
        byte[] wrong = (byte[])good.Clone();
        wrong[^1] ^= 1;
        await Expect(ScheatErrorCode.Checksum, 0, wrong);
    }

    /// <summary>A size in a damaged header must not be allocated before that much data has arrived.</summary>
    [Fact]
    public void HugeBodyInTheHeader()
    {
        Buf b = new();
        b.Put("SCHT\x15\0"u8);
        b.Varint(1000);
        b.Varint(2_000_000_000);
        b.Varint(1);
        ulong x = Common.Xxh64(b.Span);
        b.U8((uint)x & 255);
        b.U8((uint)(x >> 8) & 255);
        b.Put(new byte[1000]);
        long before = GC.GetAllocatedBytesForCurrentThread();
        Assert.Equal(ScheatErrorCode.Truncated, Check.ErrorOf(() => ScheatCodec.Decompress(new Trickle(b.Span.ToArray()), Stream.Null)));
        Assert.True(GC.GetAllocatedBytesForCurrentThread() - before < 10_000_000);
    }

    [Fact]
    public async Task Cancellation()
    {
        using CancellationTokenSource source = new();
        source.Cancel();
        await Assert.ThrowsAnyAsync<OperationCanceledException>(() => ScheatCodec.CompressAsync(new Trickle(new byte[100000]), Stream.Null, null, source.Token));
        await Assert.ThrowsAnyAsync<OperationCanceledException>(() => ScheatCodec.DecompressAsync(new Trickle(ScheatCodec.Compress(new byte[100])), Stream.Null, null, source.Token));

        /* while a frame is being compressed */
        using CancellationTokenSource later = new(300);
        byte[] data = new byte[6 << 20];
        Rng rng = new();
        for (int i = 0; i < data.Length; i++) data[i] = "abcdefgh ij\n"u8[rng.Next(12)];
        await Assert.ThrowsAnyAsync<OperationCanceledException>(() => ScheatCodec.CompressAsync(new MemoryStream(data), Stream.Null, new ScheatOptions { Level = 7, Threads = 2 }, later.Token));
    }

    [Fact]
    public void Arguments()
    {
        Assert.Throws<ArgumentNullException>(() => ScheatCodec.Compress(null!, Stream.Null));
        Assert.Throws<ArgumentNullException>(() => ScheatCodec.Decompress(Stream.Null, null!));
    }
}
