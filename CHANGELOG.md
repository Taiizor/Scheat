# Changelog

All notable changes are listed here. The project follows
[Semantic Versioning](https://semver.org); the file format has its own version number
(see [docs/FORMAT.md](docs/FORMAT.md)).

## [Unreleased]

## [1.5.0]

Level 6 becomes about ten times as fast for prose and databases, and levels 6 to 9 become up to three times as fast for
tables, logs and markup. In most cases, the results are a little smaller, too.

### Changed

- Level 6 sorts prose and databases with the Burrows-Wheeler transform instead of predicting every bit, if there are at
  least 2 MiB of them. In our tests, decompressing is 9 to 13 times as fast as before, and compressing 3 to 5 times. The
  size changes by -5 to +2 %. Larger blocks also use several processors.
- Levels 6 to 9 code bytes that are almost certain with one decision instead of eight. Tables, logs and XML are
  decompressed 2 to 3 times as fast, programs about 1.1 times. Prose at levels 7 to 9 stays as fast as it was.
- At levels 6 to 9, the model goes on with a repeat after a difference. Files become about 1 % smaller on average,
  some programs 3 % and some old Office files 8 %. No file of the benchmark grew by more than 1 %.
- **Archives of levels 6 to 9 need Scheat 1.5 or newer.** Older versions refuse them and say that the file was
  written by a newer version. Files of all older versions can be read, and levels 0 to 5 write exactly the same
  archives as version 1.4.

## [1.4.0]

Levels 6 to 9 become much faster on Linux and Windows, without any other change: the output is byte for byte the same as
that of version 1.3, and both versions read each other's archives.

### Changed

- C library and command line tool: levels 6 to 9 need less time in both directions, also with existing archives.
  Compared with the released version 1.3.0, one thread needs

  | | less time |
  |---|---|
  | Linux, x86-64 (Intel, AMD) | 23 to 42 % |
  | Linux, ARM64 | 18 to 31 % |
  | Windows, x86-64 (AMD) | 11 to 20 % |
  | macOS, ARM64 | no change |

  The model makes better use of AVX2, which most x86-64 processors made since 2013 have; the Windows version did not
  use it at all before.
- C#: level 7 needs about 20 % less time on the same processors, levels 6 and 9 a little less.
- The speed of the Rust and Go implementations does not change.

### Fixed

- On Linux, the C library now asks the system for large memory pages in every build. The code for this was left out
  without notice when building with CMake, as for all programs released so far. This is the whole gain on ARM64, and
  about half of it on x86-64.

## [1.3.0]

Programs become smaller again: those for ARM64 at all levels, and all at levels 6 to 9. The four whole
applications of the benchmark need 5 % less space at level 7 than with 1.2.

### Added

- Machine code for ARM64 is recognised wherever it is. Calls, distant jumps and the addresses of data, which
  ARM64 splits between two instructions, are made absolute and stored separately. Until now, only calls in
  complete program files were converted.
- Levels 6 to 9 model x86 and ARM64 code by instructions instead of bytes, at the same speed.

### Changed

- Small ARM64 programs can become 1 to 3 % larger at levels 1 to 3.
- **Archives with ARM64 programs, and at levels 6 to 9 those with any programs, need Scheat 1.3 or newer.**
  Older versions refuse them and say that the file was written by a newer version. Everything else, and
  programs for x86 at levels 1 to 5, can still be read by Scheat 1.2. Files of all older versions can be read.

## [1.2.0]

Programs become much smaller, and large inputs are compressed several times faster.

### Added

- Machine code for x86 and x64 is recognised wherever it is, and the addresses in it are made absolute
  and stored separately. This replaces the branch filter for x86, which only knew calls and only
  worked for whole program files.
- Shorter copies of distant data are found, down to 256 bytes in binary data.

### Changed

- **Archives that use the new layers need Scheat 1.2 or newer**; this affects most archives that
  contain programs. Older versions refuse them and say that the file was written by a newer version.
  Files of 1.0 and 1.1 can still be read.
- Levels 5 to 7 use frames of 256 MiB instead of 128 MiB. This finds more repeats, and needs more
  memory for inputs of more than 128 MiB. `--frame-size` and the options of the libraries restore the old size.
- Levels 6 and 7 keep more processors busy with large inputs.
- Tables of numbers are no longer mistaken for sound if parts of them repeat.
- Looking for compressed streams is much faster in data that merely resembles them, like large
  programs: 24 MB of Chromium take 2 instead of 61 seconds at level 2, and 19 instead of 83 at level 5.

## [1.1.0]

The output is the same as that of 1.0.0, byte for byte.

### Added

- The .NET package also contains builds for .NET 9 and .NET 11, and is tested on .NET 8, 9, 10 and 11.

## [1.0.0]

First release. Format version 1.

### Added

- Compression levels 0 to 9: store, a fast dictionary coder (1-5) and context mixing (6-9).
- Lossless recompression of data that is already compressed: ZIP and everything based on it
  (DOCX, XLSX, PPTX, ODT, EPUB, JAR, APK, ...), PDF, PNG, gzip, zlib streams, JPEG (baseline
  and progressive), GIF and base64, also nested inside each other.
- Special models for text, tables, binary records, 8-bit images, 16-bit images, and 16- and
  24-bit audio; a branch filter for x86 and ARM64 executables; removal of long repeats.
- C library and command line tool with archives of whole directories.
- Native implementations in Rust, Go and C# that produce identical files.
- Format specification, test vectors, fuzzers and a reproducible benchmark.

[Unreleased]: https://github.com/Taiizor/Scheat/compare/v1.5.0...HEAD
[1.5.0]: https://github.com/Taiizor/Scheat/compare/v1.4.0...v1.5.0
[1.4.0]: https://github.com/Taiizor/Scheat/compare/v1.3.0...v1.4.0
[1.3.0]: https://github.com/Taiizor/Scheat/compare/v1.2.0...v1.3.0
[1.2.0]: https://github.com/Taiizor/Scheat/compare/v1.1.0...v1.2.0
[1.1.0]: https://github.com/Taiizor/Scheat/compare/v1.0.0...v1.1.0
[1.0.0]: https://github.com/Taiizor/Scheat/releases/tag/v1.0.0
