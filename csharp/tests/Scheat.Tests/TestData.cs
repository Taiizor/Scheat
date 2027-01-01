// Copyright (c) 2026 Taiizor. MIT License.
using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Reflection;
using Xunit;

namespace Scheat.Tests;

/// <summary>A line of testdata/vectors/manifest.txt: what every implementation must produce.</summary>
public sealed record Vector(string Name, int Level, int Size, string Hash, int Packed, string PackedHash);

internal static class TestData
{
    private static readonly string Root = typeof(TestData).Assembly.GetCustomAttributes<AssemblyMetadataAttribute>().Single(a => a.Key == "TestData").Value!;

    public static byte[] Load(string dir, string name) => File.ReadAllBytes(Path.Combine(Root, dir, name));
    public static byte[] Sample(string name) => name == "generated" ? Generated() : Load("samples", name);
    /// <summary>Enough text to be sorted, in two sections.</summary>
    private static byte[] Generated()
    {
        byte[] text = Load("samples", "english.txt"), all = new byte[4300000 + 64];
        uint x = 1;
        for (int n = 0, k; n < all.Length - 64; n += k)
        {
            x = x * 1103515245 + 12345;
            k = 4 + (int)(x >> 27);
            text.AsSpan((int)((x >> 8) % (uint)(text.Length - 64)), k).CopyTo(all.AsSpan(n));
        }
        return all[..^64];
    }

    public static readonly IReadOnlyList<Vector> Vectors = [.. File.ReadLines(Path.Combine(Root, "vectors", "manifest.txt")).Where(l => l.Length > 0 && l[0] != '#').Select(Parse)];
    public static IEnumerable<string> Names => Vectors.Select(v => v.Name).Distinct();

    private static Vector Parse(string line)
    {
        string[] f = line.Split(' ');
        return new Vector(f[0], Int(f[1]), Int(f[2]), f[3], Int(f[4]), f[5]);
    }
    private static int Int(string s) => int.Parse(s, CultureInfo.InvariantCulture);
}

/// <summary>Helpers for the tests.</summary>
internal static class Check
{
    /// <summary>The output limit that <see cref="Decompress"/> uses unless told otherwise.</summary>
    public static ScheatDecompressOptions Threads(int n) => new() { Threads = n };

    /// <summary>Decompresses data that may be damaged. Null: it was refused. Any other exception fails the test, and so
    /// does one that the last line of defence had to translate.</summary>
    public static byte[]? Decompress(byte[] data, ScheatDecompressOptions options)
    {
        try
        {
            return ScheatCodec.Decompress(data, options);
        }
        catch (ScheatException e)
        {
            Assert.Null(e.InnerException);
            return null;
        }
    }
    public static ScheatErrorCode ErrorOf(Action action) => Assert.Throws<ScheatException>(action).ErrorCode;

    public static void Equal(byte[] expected, ReadOnlySpan<byte> actual, string what) =>
        Assert.True(actual.SequenceEqual(expected), $"{what}: content differs");

    /// <summary>Compresses, decompresses and compares. Returns the compressed data.</summary>
    public static byte[] RoundTrip(byte[] data, ScheatOptions options, string what)
    {
        options.Threads = 2;
        byte[] c = ScheatCodec.Compress(data, options);
        Assert.True(c.Length <= data.Length + (data.Length / 65536 + 1) * (ScheatCodec.MaxHeaderSize + 8), $"{what}: {c.Length} bytes are too many");
        Equal(data, ScheatCodec.Decompress(c, Threads(2)), $"{what}, level {options.Level}");
        return c;
    }

    /// <summary>XXH64, written independently of the library.</summary>
    public static string Hash(ReadOnlySpan<byte> p)
    {
        const ulong A = 11400714785074694791, B = 14029467366897019727, C = 1609587929392839161, D = 9650029242287828579, E = 2870177450012600261;
        static ulong Rot(ulong x, int r) => x << r | x >> (64 - r);
        ulong len = (ulong)p.Length, h = E;
        if (p.Length >= 32)
        {
            ulong[] v = [unchecked(A + B), B, 0, unchecked(0 - A)];
            for (; p.Length >= 32; p = p[32..]) for (int i = 0; i < 4; i++) v[i] = Rot(v[i] + BitConverter.ToUInt64(p[(8 * i)..]) * B, 31) * A;
            h = Rot(v[0], 1) + Rot(v[1], 7) + Rot(v[2], 12) + Rot(v[3], 18);
            for (int i = 0; i < 4; i++) h = (h ^ Rot(v[i] * B, 31) * A) * A + D;
        }
        h += len;
        for (; p.Length >= 8; p = p[8..]) h = Rot(h ^ Rot(BitConverter.ToUInt64(p) * B, 31) * A, 27) * A + D;
        if (p.Length >= 4) { h = Rot(h ^ BitConverter.ToUInt32(p) * A, 23) * B + C; p = p[4..]; }
        foreach (byte x in p) h = Rot(h ^ x * E, 11) * A;
        h = (h ^ h >> 33) * B;
        h = (h ^ h >> 29) * C;
        return (h ^ h >> 32).ToString("x16", CultureInfo.InvariantCulture);
    }
}

/// <summary>The random numbers of the C tests (xorshift).</summary>
internal sealed class Rng(ulong seed = 88172645463325252)
{
    private ulong _s = seed;
    public uint Next()
    {
        _s ^= _s << 13;
        _s ^= _s >> 7;
        _s ^= _s << 17;
        return (uint)(_s >> 32);
    }
    public int Next(int n) => (int)(Next() % (uint)n);
}
