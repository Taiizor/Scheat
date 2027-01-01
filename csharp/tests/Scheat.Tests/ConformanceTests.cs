// Copyright (c) 2026 Taiizor. MIT License.
using System.Linq;
using Xunit;

namespace Scheat.Tests;

/// <summary>Every implementation must produce exactly the archives in testdata, and read them.</summary>
public class ConformanceTests
{
    public static TheoryData<string> Names => [.. TestData.Names];

    [Fact]
    public void ManifestIsComplete() => Assert.True(TestData.Vectors.Count > 250);

    [Theory, MemberData(nameof(Names))]
    public void CompressesLikeTheReference(string name)
    {
        byte[] data = TestData.Sample(name);
        foreach (Vector v in TestData.Vectors.Where(v => v.Name == name))
        {
            Assert.True(data.Length == v.Size && Check.Hash(data) == v.Hash, $"{name}: the sample itself changed");
            byte[] c = ScheatCodec.Compress(data, new ScheatOptions { Level = v.Level, Threads = 1 });
            Assert.True(c.Length == v.Packed && Check.Hash(c) == v.PackedHash, $"{name}, level {v.Level}: {c.Length} bytes instead of {v.Packed}, or different ones");
        }
    }

    [Theory, MemberData(nameof(Names))]
    public void ReadsTheReferenceFiles(string name)
    {
        byte[] data = TestData.Sample(name);
        foreach (Vector v in TestData.Vectors.Where(v => v.Name == name && (v.Level is 3 or 7)))
        {
            byte[] c = TestData.Load("vectors", $"{name}.{v.Level}.scheat");
            Check.Equal(data, ScheatCodec.Decompress(c, Check.Threads(1)), $"{name}.{v.Level}");
        }
    }

    /// <summary>Archives of earlier versions must stay readable.</summary>
    [Theory]
    [InlineData("program.exe", 3), InlineData("program.exe", 7), InlineData("mixed.bin", 7)]
    [InlineData("arm64.elf", 3), InlineData("machine.bin", 7), InlineData("copies.gz", 7)]
    public void ReadsOldArchives(string name, int level) =>
        Check.Equal(TestData.Sample(name), ScheatCodec.Decompress(TestData.Load("old", $"{name}.{level}.scheat")), $"{name}.{level}");
}
