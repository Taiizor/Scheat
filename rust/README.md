# Scheat for Rust

**Lossless compression that looks inside your files.** PDF, Word, Excel, ZIP, PNG, JPEG and GIF files
are already compressed inside, so ordinary compressors gain nothing. Scheat takes them apart, models
their real content, and rebuilds them bit for bit when you decompress. Text, tables, records,
pictures and sound get models of their own.

This crate is a native Rust implementation: no dependencies, no bindings, no `unsafe`. It writes exactly
the same bytes as the C, Go and C# implementations and reads their files.

## Install

```sh
cargo add scheat
```

Needs Rust 1.85 or newer.

## Use

```rust,no_run
use scheat::{DecompressOptions, Options};

fn main() -> Result<(), scheat::Error> {
    let data = std::fs::read("report.pdf")?;

    let packed = scheat::compress(&data, &Options::new().level(7))?;
    assert_eq!(scheat::decompress(&packed)?, data);

    // data from somebody else: set limits
    let limits = DecompressOptions::new().max_output(1 << 30).max_memory(2 << 30);
    let original = scheat::decompress_with(&packed, &limits)?;

    // large files, one frame at a time
    let input = std::fs::File::open("backup.tar")?;
    let output = std::fs::File::create("backup.tar.scheat")?;
    scheat::compress_stream(input, output, &Options::default())?;
    Ok(())
}
```

`Options`: `level` 0 (store) to 9 (smallest), 5 by default; `threads`, one per processor by default, which never
changes the output; `recompress(false)` to leave compressed data inside files alone; `frame_size`.
`frame_info` reads sizes, level and memory needs from the first bytes.

`examples/scheat.rs` compresses and decompresses files. The full command line tool, with archives of whole
directories, is part of the [main repository](https://github.com/Taiizor/Scheat).

## How fast is it?

Scheat trades time for size. Measured with one thread on a cloud server (Xeon at 2.3 GHz) with files of 5 MB: level 5
compresses 2 to 3 MB per second and decompresses much faster; level 7 handles 0.5 to 0.7 MB per
second in both directions and needs several hundred megabytes of memory. Level 6 decompresses prose and databases
of 2 MB and more at 10 MB per second. PDF and Office files take
longer, because their unpacked content is several times larger. If you need hundreds of megabytes
per second, use zstd or LZ4.

Compared with the C implementation, this crate is about as fast at levels 1-5, and with sorted text at level 6. At level 7 it takes
1.2 to 1.9 times as long. The C code selects AVX2 at run time and
asks the operating system for large memory pages; safe Rust can do neither. On Linux with glibc you
can get the second part from outside: with the environment variable
`GLIBC_TUNABLES=glibc.malloc.hugetlb=1`, level 7 needed about 15 % less time in our tests.

## Safety

- `#![forbid(unsafe_code)]`.
- While compressing, everything that was taken apart is rebuilt and compared with the original.
- Damaged or malicious data leads to an `Error`, never to a panic. A small file can still
  legitimately unpack to gigabytes, so set `max_output` and `max_memory` for data you do not trust.

## More

Source, benchmarks, file format and the other implementations:
<https://github.com/Taiizor/Scheat>. MIT license.
