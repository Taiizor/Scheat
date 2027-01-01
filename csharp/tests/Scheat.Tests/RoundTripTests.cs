// Copyright (c) 2026 Taiizor. MIT License.
using System;
using System.Linq;
using System.Threading.Tasks;
using Xunit;

namespace Scheat.Tests;

public class RoundTripTests
{
    /* the samples called memory.* expand a lot and are there for the figure in the header: see the conformance tests */
    public static TheoryData<string> Names => [.. TestData.Names.Where(n => !n.StartsWith("memory.", StringComparison.Ordinal) && n != "generated")];

    /// <summary>The levels and settings the vectors do not cover.</summary>
    [Theory, MemberData(nameof(Names))]
    public void Samples(string name)
    {
        byte[] data = TestData.Sample(name);
        for (int level = 1; level <= 8; level += level == 5 ? 3 : 4) Check.RoundTrip(data, new ScheatOptions { Level = level }, name);
        Check.RoundTrip(data, new ScheatOptions { Level = 7, Recompress = false }, name);
    }

    /// <summary>Sizes around the segment and header boundaries, several kinds of content.</summary>
    [Theory, InlineData(0), InlineData(1), InlineData(2), InlineData(3), InlineData(4)]
    public void Sizes(int kind)
    {
        Rng rng = new(88172645463325252 + (ulong)kind);
        foreach (int size in (int[])[0, 1, 2, 3, 7, 15, 16, 17, 100, 4095, 32767, 32768, 32769, 65535, 65537, 98305, 131071, 300001])
        {
            byte[] b = new byte[size];
            for (int i = 0; i < size; i++)
                b[i] = (byte)(kind == 0 ? rng.Next() : kind == 1 ? 0 : kind == 2 ? "abcabd  \n"[rng.Next(9)] : kind == 3 ? (uint)((i & 1) != 0 ? 1 : i >> 3) + rng.Next() % 3 : (uint)(i % 251));
            for (int level = 1; level <= 7; level += 2) Check.RoundTrip(b, new ScheatOptions { Level = level }, $"kind {kind}, {size} bytes");
        }
    }

    /// <summary>Several groups of every kind: the number of threads must never change the output.</summary>
    [Theory, InlineData(3), InlineData(5), InlineData(7)]
    public void ThreadsDoNotMatter(int level)
    {
        byte[] b = TestData.Sample("mixed.bin"), s = new byte[b.Length * (level < 6 ? 14 : 8)];
        for (int i = 0; i < s.Length; i++) s[i] = (byte)(b[i % b.Length] ^ (i % 1021 == 0 ? i >> 9 : 0));
        byte[] one = ScheatCodec.Compress(s, new ScheatOptions { Level = level, Threads = 1 });
        foreach (int threads in (int[])(level < 6 ? [3, 8] : [3])) Check.Equal(one, ScheatCodec.Compress(s, new ScheatOptions { Level = level, Threads = threads }), $"level {level}, {threads} threads");
        foreach (int threads in (int[])(level < 6 ? [1, 4] : [4])) Check.Equal(s, ScheatCodec.Decompress(one, Check.Threads(threads)), $"level {level}, {threads} threads");
    }

    [Fact]
    public void ConcurrentCallsDoNotDisturbEachOther()
    {
        byte[] a = TestData.Sample("office.zip"), b = TestData.Sample("stereo16.wav");
        byte[] ca = ScheatCodec.Compress(a), cb = ScheatCodec.Compress(b);
        Parallel.For(0, 8, new ParallelOptions { MaxDegreeOfParallelism = 4 }, i =>
        {
            Check.Equal(i % 2 == 0 ? ca : cb, ScheatCodec.Compress(i % 2 == 0 ? a : b), "compressed");
            Check.Equal(i % 2 == 0 ? a : b, ScheatCodec.Decompress(i % 2 == 0 ? ca : cb), "decompressed");
        });
    }
}
