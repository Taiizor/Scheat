# Scheat for .NET

**Lossless compression that looks inside your files.** PDF, Word, Excel, ZIP, PNG, JPEG and GIF files are
already compressed inside, so ordinary compressors give up on them. Scheat takes them apart, models their real
content, and puts them back together bit for bit when you decompress. It also has special models for text,
tables, pictures, sound and executables.

This package is a complete implementation in managed C#: no native libraries and no dependencies. It reads and
writes the same `.scheat` files as the C, Rust and Go implementations, byte for byte.

## Install

```sh
dotnet add package Scheat
```

Built and tested for .NET 8, 9, 10 and 11, on every platform, also with trimming and Native AOT.

## Use

```csharp
using Scheat;

byte[] packed = ScheatCodec.Compress(data, new ScheatOptions { Level = 7 });
byte[] original = ScheatCodec.Decompress(packed);
```

Streams are processed frame by frame (64 to 512 MiB of input, depending on the level), so files of any size work:

```csharp
await using FileStream input = File.OpenRead("report.pdf");
await using FileStream output = File.Create("report.pdf.scheat");
await ScheatCodec.CompressAsync(input, output, cancellationToken: token);
```

Set limits when the data comes from someone you do not trust, because a small file can legitimately expand to a
gigabyte per frame. Damaged data and exceeded limits lead to a `ScheatException`; its `ErrorCode` tells the reason.

```csharp
ScheatDecompressOptions limits = new() { MaxOutput = 100_000_000, MaxMemory = 1L << 30 };
byte[] original = ScheatCodec.Decompress(packed, limits);
```

`ScheatOptions`: `Level` 0 (store) to 9 (smallest), 5 by default; `Threads`, one per processor by default, which
never changes the output; `Recompress = false` to leave compressed data inside files alone; `FrameSize`.
`ScheatCodec.TryGetFrameInfo` reads sizes, level and memory needs from the first bytes.

## How fast is it?

Scheat trades time for size, and this holds for every implementation. Measured with one thread on a cloud server
(Xeon at 2.3 GHz, .NET 10) with files of 5 MB: level 5 compresses about 2 MB per second and decompresses
much faster; level 7 handles 0.5 to 0.8 MB per second in both directions. Level 6 decompresses prose and databases of
2 MB and more at 8 MB per second. PDF and Office files take longer,
because their unpacked content is several times larger. All this is 1.2 to 1.8 times the processor time of the C
implementation. A freshly started process needs another 0.1 to 0.2 seconds until its code is compiled, which
dominates with small files and at the fast levels. If you need hundreds of megabytes per second, use zstd or LZ4.

## More

Benchmarks, the command line tool, the file format and the other implementations:
<https://github.com/Taiizor/Scheat>. MIT license.
