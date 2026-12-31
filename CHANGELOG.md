# Changelog

All notable changes are listed here. The project follows
[Semantic Versioning](https://semver.org); the file format has its own version number
(see [docs/FORMAT.md](docs/FORMAT.md)).

## [Unreleased]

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

[Unreleased]: https://github.com/Taiizor/Scheat/compare/v1.1.0...HEAD
[1.1.0]: https://github.com/Taiizor/Scheat/compare/v1.0.0...v1.1.0
[1.0.0]: https://github.com/Taiizor/Scheat/releases/tag/v1.0.0
