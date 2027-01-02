<div align="center">

# Scheat

**Lossless compression that looks inside your files**

[![CI](https://github.com/Taiizor/Scheat/actions/workflows/ci.yml/badge.svg)](https://github.com/Taiizor/Scheat/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)
[![Format: v1](https://img.shields.io/badge/format-v1-informational.svg)](docs/FORMAT.md)

[Install](#install) · [Usage](#usage) · [Libraries](#libraries) · [Benchmarks](docs/BENCHMARKS.md) · [How it works](#how-it-works) · [Türkçe](README.tr.md)

</div>

Ordinary compressors give up on PDF, Word, Excel, PNG or JPEG files, because these are already
compressed inside. Scheat takes them apart, models their real content, and puts them back together
**bit for bit** when you decompress.

<!-- bench:summary -->
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/everyday-dark.svg">
  <img src="docs/images/everyday-light.svg" alt="Chart: compressed size of everyday files, scheat -9 next to the best other program">
</picture>

On 86 public files (127 MB) that Scheat was not tuned for, `scheat -9` needs **11 % less space** than the best of 13 other programs (`zpaq -m5`). The default level 5, which unpacks about 50 times as fast as either, needs 6 % less than the best of the rest (`7z LZMA2 ultra`). For 4 whole applications (799 MB), level 5 needs 2 % less space than the best of two 7-Zip settings, and level 7 21 % less. [All numbers, the method, and where Scheat loses](docs/BENCHMARKS.md)
<!-- /bench:summary -->

- **Looks inside** ZIP and everything built on it (DOCX, XLSX, PPTX, ODT, EPUB, JAR, APK, …), PDF, PNG,
  gzip, JPEG, GIF and base64, even when nested.
- **Models for what the data really is:** text, tables, binary records, pictures, sound, executables.
- **Levels 0 to 9**, from fast to very small.
- **Four native implementations** in C, Rust, Go and C#. No dependencies, no bindings, and all of them
  produce identical files.
- **Safe:** everything that was taken apart is rebuilt and compared while compressing, every archive
  has checksums, the decoder is fuzzed, and limits protect against decompression bombs.

> [!NOTE]
> Scheat is made for archives, backups and distribution, where size matters more than time. If you
> need hundreds of megabytes per second, use [zstd](https://github.com/facebook/zstd) or
> [lz4](https://github.com/lz4/lz4). [Where Scheat loses](docs/BENCHMARKS.md#where-scheat-loses) is
> documented as carefully as where it wins.

## Install

**Command line tool:** download it from the [releases page](https://github.com/Taiizor/Scheat/releases),
or build it (needs CMake and a C11 compiler):

```sh
git clone https://github.com/Taiizor/Scheat && cd Scheat
cmake -S c -B build && cmake --build build --config Release --parallel
sudo cmake --install build
```

**Libraries**

| | |
|---|---|
| Rust 1.85+ | `cargo add scheat` |
| Go 1.25+ | `go get github.com/Taiizor/Scheat/go` |
| C#, .NET 8 to 11 | `dotnet add package Scheat` |
| C / C++ | `find_package(scheat)`, link `Scheat::scheat` |

If a registry does not have the package yet, use a clone: `cargo add --path Scheat/rust` or
`dotnet add reference Scheat/csharp/src/Scheat/Scheat.csproj`.

## Usage

```sh
scheat compress report.pdf              # -> report.pdf.scheat (level 5)
scheat compress -9 photos/              # -> photos.scheat, a whole directory, smallest size
scheat decompress photos.scheat         # extract
scheat list photos.scheat               # what is inside?
scheat test photos.scheat               # still intact?
tar c src | scheat c -3 > src.scheat    # pipes work, too
```

Inputs are never deleted and nothing is overwritten without `--force`. See `scheat --help`.

### Which level?

<!-- bench:levels -->
| Level | Good for | Size | Compress | Decompress | Memory |
|:-:|:--|--:|--:|--:|--:|
| 0 | storing, with checksum and directory | 100.0 % | 489 | 622 | 31 MiB |
| 1 | the fastest; never looks inside files | 34.6 % | 16.3 | 36 | 44 MiB |
| 2 | fast, looks inside files | 31.1 % | 10.5 | 40 | 56 MiB |
| 3 | daily backups | 29.6 % | 4.9 | 42 | 81 MiB |
| 4 | a bit smaller | 26.4 % | 2.7 | 43 | 121 MiB |
| 5 | **default**: usually smaller than xz and 7-Zip, unpacks quickly | 25.6 % | 2.1 | 45 | 124 MiB |
| 6 | archives on a smaller time budget; fast with prose and databases | 20.6 % | 2.9 | 3.9 | 271 MiB |
| 7 | archives | 20.2 % | 1.0 | 1.0 | 402 MiB |
| 8 | long-term archives | 19.8 % | 1.0 | 1.0 | 725 MiB |
| 9 | the smallest result, patience required | 19.3 % | 0.8 | 0.8 | 964 MiB |

Size in percent of the original, MB/s with one thread, for `dickens`, `ooffice`, `osdb`, `xml` (31.78 MB) on a virtual server; for comparison, `xz -9e`: 26.9 %, 1.6, 76. Levels 1-5 include decompressing and comparing the result. Office files, PDFs and pictures gain far more than these files. Larger inputs use several threads.
<!-- /bench:levels -->

Decompression uses about as much memory as compression. The number of threads never changes the
result.

## Libraries

<details open><summary><b>Rust</b></summary>

```rust
use scheat::{compress, decompress, Options};

let packed = compress(&data, &Options::default().level(7))?;
let original = decompress(&packed)?;
```
</details>

<details><summary><b>Go</b></summary>

```go
import scheat "github.com/Taiizor/Scheat/go"

packed, err := scheat.Compress(data, &scheat.Options{Level: 7})
original, err := scheat.Decompress(packed, nil)
```
</details>

<details><summary><b>C#</b></summary>

```csharp
using Scheat;

byte[] packed = ScheatCodec.Compress(data, new ScheatOptions { Level = 7 });
byte[] original = ScheatCodec.Decompress(packed);
```
</details>

<details><summary><b>C</b></summary>

```c
#include <scheat.h>

scheat_params params;
scheat_params_init(&params, 7);
uint8_t *packed;
size_t packed_size;
scheat_status s = scheat_compress_alloc(&packed, &packed_size, data, size, &params);
if (s != SCHEAT_OK) fprintf(stderr, "%s\n", scheat_strerror(s));
/* ... */
scheat_free(packed);
```
</details>

When you decompress data you do not trust, set the output and memory limits that every library
offers.

## How it works

1. **Unpack.** Compressed streams inside the data are found and decoded. To restore them exactly,
   Scheat predicts the decisions of the program that made them and stores only the differences,
   often a few hundred bytes. A stream that cannot be rebuilt exactly is left alone.
2. **Transform.** Addresses in machine code become absolute; long repeats are removed.
3. **Recognise.** Every 32 KB, Scheat decides what it is looking at: text, records, pixels, samples
   or noise.
4. **Predict and code.** Levels 1-5 use a dictionary coder in the tradition of LZMA. Levels 6-9 let many
   small models vote on every single bit, in the tradition of PAQ, and pass over what is almost
   certain anyway. Level 6 sorts prose and databases instead (the Burrows-Wheeler transform), which is ten
   times as fast. Pictures and sound are predicted from their neighbourhood.

More in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md); the file format is specified in
[docs/FORMAT.md](docs/FORMAT.md).

## Is it reliable?

Losing data would be the worst thing a compressor can do. What protects you:

- A stream inside a file is only taken apart after it has been rebuilt and compared. Then the whole
  step is undone and compared once more.
- Every frame carries a 64-bit checksum of the original data.
- The command line tool decompresses its own output and compares it with the input before it reports
  success: always at levels 1-5, with `--verify` at the slow levels 6-9.
- Four implementations in four languages must produce the same bytes. Comparing them on thousands of
  damaged and crafted inputs has already uncovered bugs that ordinary tests had missed.
- Address, undefined behaviour and thread sanitizers and fuzzers are part of the test suite.

Scheat is nevertheless young. **Keep a second copy of anything you cannot replace**, as with any
archive.

## Contributing

Bug reports and files that compress badly are especially welcome. See
[CONTRIBUTING.md](CONTRIBUTING.md), [SECURITY.md](SECURITY.md) and the
[Code of Conduct](CODE_OF_CONDUCT.md).

## Credits

Scheat stands on ideas of others: context mixing from Matt Mahoney's
[PAQ](http://mattmahoney.net/dc/), dictionary coding from Igor Pavlov's LZMA, recompression from precomp,
preflate and packJPG, coefficient modelling from Lepton, and XXH64 by Yann Collet. To rebuild deflate
streams, Scheat imitates the match search and Huffman construction of zlib by Jean-loup Gailly and Mark
Adler. Everything in this repository is an implementation of its own.

[Scheat](https://en.wikipedia.org/wiki/Beta_Pegasi) is also a star, β Pegasi: a red giant whose size
varies.

## License

[MIT](LICENSE) © 2026 Taiizor
