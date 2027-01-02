# Scheat for Go

Lossless compression that looks inside your files: PDF, ZIP and Office documents, PNG, JPEG,
GIF, gzip and base64 are taken apart, modelled by what they really contain, and rebuilt bit for
bit. Text, tables, executables, pictures and sound have models of their own.

This is a native implementation: pure Go, standard library only, no cgo, no assembly, no
`unsafe`. For the same input and level it produces exactly the same bytes as the C, Rust and C#
implementations, on every processor and with any number of goroutines.

[Main repository](https://github.com/Taiizor/Scheat) ·
[Format](https://github.com/Taiizor/Scheat/blob/main/docs/FORMAT.md) ·
[Architecture](https://github.com/Taiizor/Scheat/blob/main/docs/ARCHITECTURE.md)

## Install

```sh
go get github.com/Taiizor/Scheat/go
```

Go 1.25 or newer.

## Use

```go
import scheat "github.com/Taiizor/Scheat/go"

packed, err := scheat.Compress(data, nil)           // level 5
original, err := scheat.Decompress(packed, nil)

packed, err = scheat.Compress(data, &scheat.Options{Level: 9}) // 1 fastest ... 9 smallest
```

Streams, one frame at a time:

```go
w, err := scheat.NewWriter(file, &scheat.Options{Level: 3})
_, err = io.Copy(w, input)
err = w.Close() // writes the rest: check this error

r, err := scheat.NewReader(file, nil)
_, err = io.Copy(output, r)
```

Data you do not trust should be decompressed with limits. A few bytes can ask for gigabytes,
and a Go program cannot recover from running out of memory:

```go
original, err := scheat.Decompress(packed, &scheat.DecompressOptions{
	MaxOutput: 100 << 20,
	MaxMemory: 1 << 30,
})
if errors.Is(err, scheat.ErrLimit) { ... }
```

Good to know:

- `Options.Level` 0 is the default (level 5), so that `Options{Threads: 2}` does what it looks
  like. To store data without compressing it, use `scheat.NoCompression`; that is what the
  command line tool calls `-0`.
- `Threads` never changes the output.
- A `Writer` keeps a whole frame in memory (64 to 512 MiB of input, depending on the level), and
  compressing it takes several times as much. Set `Options.FrameSize` to use less.
- `Info` reads the sizes, the level and the memory needed from the first 32 bytes.
- Archives of several files, as the command line tool makes them, contain a tar stream: read
  them with `NewReader` and `archive/tar`.

## Speed

Scheat trades time for size; if you need hundreds of megabytes per second, use zstd or lz4. One
thread of a 2.3 GHz Xeon, CPU time, 5 MB of English text and 5 MB of Windows programs, compared with the C
library (gcc 13 -O3, AVX2):

| | Compress | Decompress |
|---|---|---|
| Level 3, text / programs | 5.7 / 5.1 MB/s | 42 / 33 MB/s |
| Level 5, text / programs | 1.7 / 2.3 MB/s | 48 / 34 MB/s |
| Level 6, text / programs | 2.8 / 0.65 MB/s | 9.5 / 0.70 MB/s |
| Level 7, text / programs | 0.43 / 0.42 MB/s | 0.44 / 0.42 MB/s |
| Time relative to C, levels 3 and 5 | 1.2 to 1.3 | 0.9 to 1.0 |
| Time relative to C, level 6, text | 1.6 | 1.1 |
| Time relative to C, level 7 | 2.2 to 2.5 | 2.3 to 2.4 |

Level 6 sorts prose and databases of 2 MB and more, which is much faster than predicting every bit. Apart from that,
the difference at levels 6 to 9 comes from vector instructions and large memory pages, which Go
does not offer. More threads help from about 1 MB of input on at levels 6 and 7, and from 8 to 32 MB
at the others.

`go test -bench .` measures small files on your machine.

## Tests

`go test ./...` compares the output with the vectors in `../testdata`, which every
implementation has to match, and feeds the decoder with damaged data; `-short` takes less time.
`go test -fuzz FuzzDecompress` and `-fuzz FuzzRoundtrip` go on looking.

The signal predictor is floating point code whose results must be identical everywhere. On
arm64, ppc64le, riscv64 and s390x, Go fuses `x*y + z` unless the product is converted with
`float64(...)`: keep these conversions when you change `rls.go` or `common.go`, and run the
tests on one of these processors (`GOARCH=arm64 go test -c`, then `qemu-aarch64 go.test`).

## License

MIT
