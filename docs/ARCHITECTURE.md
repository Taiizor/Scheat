# Architecture

How a file travels through Scheat, and where to find each step.

```
input ── frames (64-512 MiB) ── layers ── segments (32 KB) ── groups ── arithmetic coder
                                  │            │                │
                                  │            │                └ coded in parallel
                                  │            └ text, records, pixels, sound or noise?
                                  └ unpack ZIP/PDF/PNG/JPEG/..., machine code, long repeats
```

| Step | C | Rust | Go | C# |
|---|---|---|---|---|
| Public API, frames, jobs | `frame.c` | `frame.rs`, `lib.rs` | `frame.go`, `scheat.go` | `Frame.cs`, `ScheatCodec.cs` |
| Finding and rebuilding streams | `recompress.c` | `recompress.rs` | `recompress.go` | `Recompress.cs` |
| Deflate / JPEG / GIF | `deflate.c`, `jpeg.c`, `gif.c` | `deflate.rs`, `jpeg.rs`, `gif.rs` | `deflate.go`, `jpeg.go`, `gif.go` | `Deflate.cs`, `Jpeg.cs`, `Gif.cs` |
| Addresses in x86 code | `split.c` | `split.rs` | `split.go` | `Split.cs` |
| Addresses in ARM64 code | `arm64.c` | `arm64.rs` | `arm64.go` | `Arm64.cs` |
| Long repeats, old branch filter | `filters.c` | `filters.rs` | `filters.go` | `Filters.cs` |
| Uncompressed pictures and sound | `media.c` | `media.rs` | `media.go` | `Media.cs` |
| Choosing a model per segment | `analyse.c` | `analyse.rs` | `analyse.go` | `Analyse.cs` |
| Dictionary coder (levels 1-5) | `lz.c` | `lz.rs` | `lz.go` | `Lz.cs` |
| Context mixing (levels 6-9) | `mix.c`, `mix_code.inc`, with AVX2 `mix_avx2.c`, `mix_avx2.inc` | `mix.rs` | `mix.go` | `Mix.cs`, `MixAvx2.cs` |
| Sorted text (level 6) | `bwt.c` | `bwt.rs` | `bwt.go` | `Bwt.cs` |
| Contexts for machine code | `code.h`, `mix_code.inc` | `code.rs` | `code.go` | `Code.cs` |
| Signal coder | `sampled.c`, `rls.h` | `sampled.rs`, `rls.rs` | `sampled.go`, `rls.go` | `Sampled.cs`, `Rls.cs` |
| Tables, coder, checksums | `common.c`, `common.h` | `common.rs` | `common.go` | `Common.cs` |

The command line tool exists once, in C (`c/cli`).

## Levels

| Level | General data | Recompression | Signals | Groups | Frame |
|---|---|---|---|---|---|
| 0 | stored | – | – | – | 64 MiB |
| 1 | LZ, greedy, one candidate | – | – | 4 MiB | 64 MiB |
| 2 | LZ, lazy, 6 candidates | yes | – | 4 MiB | 64 MiB |
| 3 | LZ, lazy, 32 candidates | yes | yes | 8 MiB | 64 MiB |
| 4 | LZ, optimal parsing, binary trees, 12 steps | yes | yes | 8 MiB | 64 MiB |
| 5 | LZ, optimal parsing, binary trees, 48 steps | yes | yes | 16 MiB | 256 MiB |
| 6 | sorting for prose and databases, otherwise mixing, 6 contexts | yes | yes | 0.5-8 MiB, at most 32 | 256 MiB |
| 7 | mixing, 9-10 contexts | yes | yes | 0.5-8 MiB, at most 32 | 256 MiB |
| 8 | mixing, 9-10 contexts, larger tables | yes | yes | 4-8 MiB, at most 8 | 256 MiB |
| 9 | mixing, 14 contexts | yes | yes | one | 512 MiB |

With context mixing, more than four groups are only formed if each gets 8 MiB, and then a multiple of
four, so that no processor waits for the last ones.

Sorted text is not divided into groups, but into blocks of up to 64 MiB; larger blocks find more in common. Whether
sorting or mixing is better cannot be seen from the bytes alone: program sources and tables look like text, but need up
to a third more space when sorted. So level 6 tries both on a piece of every megabyte, or of one of several
similar ones (`find_text` in `analyse.c`). With less than 2 MiB of such text, mixing needs less space.

The mixing model first asks whether the next byte is simply the one that followed the last time. If it is almost certain
of that, one decision takes the place of eight, and the contexts are not even looked at. Tables, logs and markup
become two to three times as fast this way, and not larger.

Layers are applied at every level except 0. Machine code is recognised by its content, not by file
headers: programs inside archives, installers and parts of programs count, too. The layers that take the
addresses out also tell the mixing model where code is. There, the model predicts instructions instead of
bytes: which opcodes came before, which registers they used, and what the same opcode looked like last time.

## Principles

**Never trust the prediction of how a file was made.** A compressed stream inside the
data is only taken apart after it has been put back together from the recorded
information and compared with the original. Finally the encoder undoes the whole layer from
its own output and compares again; if anything differs, the layer is not used. Everything
unusual is simply left alone.

**Parallelism without losing much.** Context mixing learns while it codes, so
independent blocks would each start knowing nothing. The first part of the data is
therefore coded alone (the *warm-up*), and every group starts with a copy of that model.
Copies of data in other groups are removed beforehand by the long-repeat layer; copies in
the same group only if they are very long, because the coder handles the others better.

**Same input, same output.** The number of threads, the processor, the compiler and the
programming language never influence the result. This makes results reproducible and
testing simple: `testdata/vectors/manifest.txt` lists what every implementation must
produce.

## Rules for ports

The C code is the reference. The four implementations follow the same structure on
purpose, so that a change can be carried over file by file.

1. Integer types and widths matter. Unsigned arithmetic wraps; signed values never
   overflow; `>>` on signed numbers is arithmetic; division truncates towards zero.
2. Floating point appears in two places only: building the numeric tables (`common`) and
   the RLS predictor (`rls`). Use binary64, keep the order of operations, and make sure the
   compiler neither fuses multiply-add nor reorders. (Go fuses on some processors: wrap
   products in an explicit `float64(...)` conversion.) The constant 1/0.998 must be the
   double `1.002004008016032`.
3. Damaged input must lead to an error, never to a crash or to wrong data. Memory must not
   be allocated in proportion to unchecked numbers.
4. Encoders must reproduce the vectors exactly.
