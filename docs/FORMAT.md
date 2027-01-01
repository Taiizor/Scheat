# The Scheat format, version 1

This document describes `.scheat` files precisely enough to write a compatible
decoder. The C sources in [`c/src`](../c/src) are the reference; where this text
and the sources disagree, the sources (and the vectors in
[`testdata/vectors`](../testdata/vectors)) are right, and the text is a bug.

*Conventions.* All numbers are little-endian unless noted. `u8`, `u16`, `u32`,
`u64` are unsigned integers. `varint` is an unsigned LEB128 number: seven bits per
byte, least significant group first, the high bit marks continuation. `>>` on
signed numbers is an arithmetic shift. `segment` always means 32768 bytes.

## 1. File

A file is a sequence of one or more **frames**. Every frame is independent;
concatenating files gives a valid file whose content is the concatenation. There is
no index and no trailer. The reference tool starts a new frame every 64 to 512 MiB
of input, depending on the level.

## 2. Frame

| Field | Type | Meaning |
|---|---|---|
| magic | 4 bytes | `53 43 48 54` (`SCHT`) |
| version, level | u8 | high nibble: format version (1); low nibble: level 0-9, informative |
| flags | u8 | bit 0: content is a tar stream made by the tool; bit 1: stored; bit 2: has layers with ids 4 or 5 (since Scheat 1.2); bit 3: has layer 6 or segments of machine code (since Scheat 1.3); bit 4: has segments of kind 5, or a codec above 4 (since Scheat 1.5); others must be 0 |
| content size | varint | at most 2^30 |
| body size | varint | bytes after the header, checksum included |
| memory | varint | MiB a single-threaded decoder needs, rounded up (see below) |
| header check | u16 | low 16 bits of XXH64 (seed 0) over all previous header bytes |
| body | | see below |
| content check | u64 | XXH64 (seed 0) of the content |

*Memory* is an upper bound that decoders must enforce, so that callers can rely on it. In bytes,
with one thread and without the compressed data itself, it is the content size plus the larger of

1. T (if there are layers), plus the larger of two: the need of the general segments, which is their total
   size divided by the number of groups, and the size of one model (two if W > 0); and the need of a block
   of sorted text. Both are computed by `plan_memory` in `frame.c`;
2. the most demanding layer, plus the *scratch* memory. A layer needs the size of its data (T for the
   last one, otherwise the original size of the next layer) and the size of its result. The result
   does not count for the first layer, whose result is the content, and for the branch filter, which
   works in place. Scratch is the largest extra need of any embedded stream: 128 bytes per block for
   a JPEG, the size of the filtered rows for a PNG.

A frame that needs more than its header says is damaged, and so is one that claims more than
65536 MiB. While rebuilding streams, decoders must stop as soon as the result exceeds the original
size of the layer or the scratch memory exceeds what the header leaves for it. Stored frames say 0.

Unknown versions and unknown flag bits must be refused. If the *stored* flag is set,
the body is the content itself followed by the content check.

## 3. Body

```
varint  number of layers (at most 8)
        per layer, in the order the encoder applied them:
          u8      layer id (section 4)
          varint  size of the data before this layer
          varint  size of the layer's side information
varint  T: size of the data after all layers
runs    until all ceil(T / 32768) segments are described:
          varint  (count - 1) << 3 | kind
          varint  parameter                        (absent for kinds 4 and 5)
if there are segments of kind 0:
          u8      codec << 5 | table_bits
          varint  W: number of warm-up segments
per kind 0..3 and 5 that occurs:
          varint  number of groups (1..256)
varint  size of every job's stream, in job order
bytes   side information of every layer, in the order above
bytes   the job streams, in job order
bytes   the raw segments (kind 4), in order
```

The first layer's "size before" is the content size. Without layers, T equals the
content size. A decoder must refuse sizes above 2^31 and sizes above
`64 * content size + 64 MiB + 32768`.

### Segments

The transformed data is cut into segments of 32768 bytes (the last one may be
shorter). Each has a kind:

| Kind | Name | Coded by | Parameter |
|---|---|---|---|
| 0 | general | codec given above (section 6 or 7) | section 7: 0 text, 1 binary, 2-16383 record length, pixels, or machine code |
| 1 | mono | signal coder (section 8) | sample layout |
| 2 | stereo | signal coder | sample layout |
| 3 | pixels | signal coder | pixels |
| 4 | raw | nothing | none |
| 5 | sorted text | section 9 (only with flag bit 4) | none |

A *pixel* parameter is `class << 14 | row`: rows of `row` bytes (32-16383) and
1, 3 or 4 bytes per pixel for class 1, 2, 3.

A *machine code* parameter (only with flag bit 3) is 65536 for x86 code in 32 bits, 65537 in 64 bits, both as
layer 4 leaves it, or 65540-65543 for ARM64 code as layer 6 leaves it, with the phase in the low two bits.

A *sample layout* is: bits 0-12 image width in samples (mono only; 0: not an image,
otherwise 32-4096), bit 13 big-endian samples, bit 14 samples of 24 instead of 16
bits, bits 15-17 the offset of the first complete sample frame in the segment. Within
a run, the offset of the next segment is `(offset - 32768) mod frame`, where `frame`
is the size of one sample of every channel in bytes.

### Jobs

The segments of each kind, in order, form a list. Kind 0: the first W segments are
the *warm-up*. The remaining n segments of a list are divided into G groups; group g
holds list items `W + n*g/G` up to `W + n*(g+1)/G` (integer division, W = 0 for the
other kinds). Every group is one **job** with its own arithmetic coder stream. Job
order: the warm-up (if W > 0), kind 5, the groups of kind 3, 2, 1, then those of kind 0.

The groups of kind 5 are called *blocks* and have at most 2048 segments (64 MiB). A block of n segments has
S = ceil(n / 128) *sections*, and each section, with the segments `n*i/S` up to `n*(i+1)/S`, is one job.

A job sees its segments as one contiguous buffer. General jobs that use context
mixing with W > 0 start from a copy of the model left behind by the warm-up job, and
their buffer starts with the warm-up data as history. All other jobs start with a
fresh model. Adjacent segments of a job whose indices are consecutive and whose
parameters continue each other are coded in one go; this matters wherever a rule
below refers to the start of a *stretch*.

## 4. Layers

Layers transform the whole buffer. A decoder undoes them in reverse order.

### 4.1 Recompression (id 1)

Compressed streams inside the data are replaced by their uncompressed content.
Side information:

```
varint  size of the plan
varint  number of batches B
varint  size of each batch stream, B times
bytes   plan
bytes   batch streams
```

The plan is an arithmetic coder stream (section 5) listing the streams: count, then
for each one the distance from the end of the previous one, kind, size of the
replacement, whether a new batch starts, and parameters depending on the kind. Each
batch stream holds what is needed to rebuild the streams of the batch exactly:

* **deflate, zlib, PNG.** The decisions of the original encoder (literal, or match
  with length and distance) are predicted by imitating zlib's match search with one of
  the parameter sets in `deflate.c`; only mispredictions are coded. Block boundaries,
  block types and Huffman tables are predicted as well. For zlib and PNG the header
  bytes are in the plan and the Adler-32 is recomputed. PNG image data is re-split into
  IDAT chunks. If `row` is non-zero, scanline filters were undone: the replacement
  holds all filter bytes first, then the plain pixels.
* **JPEG.** The replacement holds everything but the entropy coded data. The DCT
  coefficients are in the batch stream, coded with the model in `jpeg.c`. At most 200 scans and
  `512 * original size + 1 MiB` bytes of coefficients are allowed, and the original sizes of all JPEGs
  of a layer must not exceed the size of its input.
* **GIF.** The replacement is the array of palette indices. The LZW codes are rebuilt by
  a greedy encoder; the positions of the clear codes are coded.
* **base64.** The replacement is the decoded data. Line length and line ending are in the
  plan.

The layer can occur several times, for example for a PNG inside a ZIP inside a gzip file.

### 4.2 Branch targets (id 2)

Relative call targets in executables are made absolute. Side information: varint count,
then per region varint gap since the previous region's end and varint
`length << 2 | architecture` (1: x86, 2: ARM64). See `branch_inverse()` in `filters.c`.
Encoders no longer use this layer: layer 4 has replaced it for x86 in Scheat 1.2, layer 6 for ARM64 in 1.3.

### 4.3 Long repeats (id 3)

Copies of at least 2048 bytes are removed. Side information: varint count, then per
copy: varint number of bytes to take from the input first, varint length - 2048, varint
distance (at least the length).

### 4.4 Machine code (id 4)

For x86 code in 32 and 64 bits. The addresses in calls, jumps and data accesses are made absolute and
moved out of the code into three streams. Side information:

```
varint  number of regions
        per region:
          varint  gap since the end of the previous region, in blocks of 4096 bytes
          varint  length in blocks * 2 + 1 if the code is 64-bit
varint  number of addresses in stream 0 (calls), 1 (jumps), 2 (data)
bytes   arithmetic coder stream with one decision per place where an address may follow
```

The data is: everything but the addresses, zero bytes up to a multiple of 4, then the three streams
of 32-bit big-endian numbers. A region starts at a multiple of 4096 of the original data; the last one
may be cut off by its end.

To undo it, copy bytes one after the other. Inside a region, look at every copied byte `x` that has at
least 4 bytes of the region behind it, and at the two bytes `q`, `p` of the restored data before it (0
before the start of the data). The first line that fits decides:

| Condition | Stream | Context of the decision |
|---|---|---|
| `x = e8` | 0 | `p` |
| `x = e9` | 1 | 256 |
| `p = 0f`, `x = 80..8f` | 1 | 257 |
| 64-bit region, `x & c7 = 05`, `p` in list A, or `q = 0f` and `p` in list B | 2 | 258 + `p` |

- List A: `03 0b 23 2b 33 38 39 3a 3b 63 80 81 83 85 88 89 8a 8b 8d c6 c7 f6 ff`
- List B: `10 11 12 16 28 29 2e 2f 54 57 58 59 5c 5e 6e 6f 7f af b1 b6 b7 be bf c1 ef`

If a line fits, decode one adaptive bit with that context. If it is 1, take the next number of the
stream, subtract the position in the original data right behind the address (modulo 2^32), and write the
result as 4 little-endian bytes; the next byte examined is the one after them.

### 4.5 Copies (id 5)

Like id 3, with shorter copies and compact side information: a varint with the number of copies, then
an arithmetic coder stream. For each copy: the gap (`rc_num`), `(length - 256) / 4` (`rc_num`), one
adaptive bit that tells whether the distance is the same as that of the previous copy (0 for the first),
and if not, the distance (`rc_num`). Gap, length and distance have adaptive models of their own.

### 4.6 ARM64 code (id 6)

Addresses in calls, distant jumps and data accesses are made absolute and moved into three streams.
The instructions stay in place, with the most significant byte first. Side information:

```
varint  number of regions
        per region:
          varint  gap since the end of the previous region, in blocks of 4096 bytes
          varint  length in blocks * 4 + phase
          varint  page offset, 0 to 1023
varint  number of addresses in stream 0 (calls), 1 (jumps), 2 (data)
bytes   arithmetic coder stream: one adaptive bit per marked instruction, with the stream as the context
```

The data is: the original data with changed instructions, zero bytes up to a multiple of 4, then the
three streams of 32-bit big-endian numbers. If a region begins with block `f`, its instructions are the
32-bit words at `a = 4096 f + phase`, `a + 4`, ... that end before the region or the data does. All
other bytes are unchanged. The *instruction number* of the word at `i` is
`1024 f + page offset + (i - a) / 4`; the number divided by 1024 is its *page*.

To undo it, read every instruction as a big-endian number `w` and write it in little-endian order after
the following changes. For every register 0-31 there may be a *waiting* number, none at the start of a
region. `d` and `n` are bits 0-4 and 5-9 of `w`.

| `w` | Change |
|---|---|
| `94000000` (BL) or `14000000` (B) | Decode a bit with context 0 or 1. If it is 1, take the next number of that stream, subtract the instruction number, and put the low 26 bits into bits 0-25. |
| `w & 9f000000 = 90000000` (ADRP) | Nothing waits for register `d` any longer. If bits 5-23, 29 and 30 are all 0, decode a bit with context 2. If that is 1, take the next number `x` of stream 2. `x / 4096` minus the page of the instruction is the distance: its bits 0-1 become bits 29-30, its bits 2-20 become bits 5-23. `x mod 4096` waits for register `d` during the next 8 instructions. |
| ADD, load or store with an offset (below), and a number waits for register `n` | If bits 10-21 are 0, they become that number, shifted right by `s`. Nothing waits for register `n` any longer. |

Instructions with an offset are those with `w & ffc00000 = 91000000`, where `s = 0`, and those with
`w & 3b000000 = 39000000`, where `s` is the number in bits 30-31, plus 4 if bits 23 and 26 are both 1;
the latter only if `s` is at most 4.

## 5. Arithmetic coder

A binary arithmetic coder with 64-bit state and 16-bit probabilities. To decode a bit
that is 1 with probability p/65536:

```
bound = (range >> 16) * p
if code < bound:  bit = 1; range = bound
else:             bit = 0; code -= bound; range -= bound
if range < 2^32:  range <<= 32; code = code << 32 | next 32 bits (big-endian)
```

Initially `range = 2^64 - 1` and `code` is the first 64 bits of the stream. The encoder
may drop up to four trailing zero bytes; missing bytes read as zero. A decoder that
needs more than 8 bytes beyond the end must report an error.

*Adaptive bits* (`Prob`) average a fast and a slow estimate (shifts 5 and 8), clamped to
32..65503. Trees code n-bit numbers most significant bit first, with one adaptive bit
per tree node. Numbers of unknown size use an adaptive Elias-gamma code (`rc_num`).

*Numeric tables.* `stretch(p) = round(256 * ln(p / (1 - p)))` for 4096 values of p, and
its inverse `squash`. The entries are computed from `+ - * /` on binary64 as in
`common.c`, which gives the same integers everywhere.

## 6. Codec 0: dictionary coder

LZ77 with a 12-state history, four repeated distances and context-coded tokens in the
style of LZMA (`lz.c`). The first (raw) bit tells whether the low two bits of the position
are used as context. Lengths are 2-273.

## 7. Codecs 1-3 and 5-7: context mixing

Every bit is predicted by 6, 9-10 or 14 context models (codec 1, 2, 3) plus a match
model; a gated linear network with integer weights combines the predictions, adaptive
probability maps refine the result (`mix.c`, `mix_code.inc`). The contexts depend on the
segment parameter: words and columns for text, skipping contexts for binary data, the
rows above for records, and a least-squares pixel prediction for images. All arithmetic
is integer, except for that pixel prediction. In machine code the contexts are made of whole
instructions. For x86, a small parser (`code.h`) tells which part of an instruction comes next; it
starts anew with every stretch, does not know every instruction, and decides only what a context is.

**Codecs 5, 6 and 7** (since Scheat 1.5, only with flag bit 4) are codecs 1, 2 and 3 with two changes.

- The match model follows a match even after a wrong guess, until eight guesses in a row were wrong. If fewer than
  six bytes agreed since the last wrong one, it looks for a new place, like codecs 1-3, but compares at most 32 bytes.
- Before anything else, except in pixels, the model estimates from four adaptive probabilities whether the next byte is
  the one that follows the match: by the length of the match and the last four guesses, by the last byte, the last
  four bytes, and the word so far, the latter three together with the expected byte (`sure_guess`, `sure_learn` in
  `mix_model.h`). If the estimate is at least 65000/65536, the answer is coded as one bit. If it is yes, the byte is
  complete, and no other part of the model sees or learns it; only the history goes on. In all other cases the byte is
  coded as usual. The four probabilities learn from every estimate; the latter three are left out while the first one
  is below 52000/65536.

Codec 4 is invalid. `table_bits` is 10 to 22. The model tables have `min(2^table_bits, smallest power of two >= max(1024, size / 2))` buckets of 64
bytes per context, where `size` is 32768 times the number of segments a job sees at most:
W plus the group size, rounded up.

## 8. Signal coder

Samples or pixels are predicted by recursive least squares (`rls.h`), and the rounded
error is coded with a context derived from the size of recent errors (`sampled.c`).

**This is the only part of the format that needs floating point.** The operations are
restricted to `+ - * /` and comparisons on IEEE-754 binary64 with round-to-nearest, and
are carried out in exactly the order of `rls.h`. Implementations must not use fused
multiply-add, extended precision or reassociation: the smallest difference makes the
decoder lose track. The content check detects such a mistake.

## 9. Sorted text

A block is transformed as a whole by Burrows and Wheeler's method (`bwt.c`). Think of all n + 1 suffixes of the block,
including the empty one, in ascending order: a suffix comes before every longer one that begins with it. The result
lists the byte *before* each suffix, without the suffix that is the whole block, which has none. So it has n bytes, and
takes the places of the block's segments, in order.

The first section begins with eight numbers of 32 bits (raw, most significant bit first): the position in the sorted list
(the empty suffix has position 0) of the suffixes that start at 0, d, 2d, ... 7d, where `d = n / 32768 * 4096` (integer
division). One would be enough; eight allow a decoder to work in eight places at once.

Then every section, with a model of its own, codes its bytes. Let `last` be the last byte (initially 0), `run` the
number of times it was repeated, and `other` the byte before the run (initially 0). Probabilities have 16 bits and move
by `1/2^rate` of the distance; all guesses are clamped to 16..65519.

1. If `run` >= 3, one bit says whether `last` comes again. Its probability is `(5a + 6b + 5c) >> 4` with `a` by the length
   of the run (rate 7), `b` by its length, more roughly, and `last` (rate 5), and a single `c` (rate 4).
2. Otherwise, or if the answer is no, the byte follows, most significant bit first. With `r` being the bits so far after
   a leading 1, `p = (7 recent[r] + 7 after[last][r] + 2 after[other][r]) >> 4`. An interpolated table with 17 entries,
   selected by min(run, 3), by whether the byte can still be `last`, and by `r`, gives `q`; the guess is
   `(3q + p) >> 2`. `recent` has the rate 2, `after[last]` 4, and the two table entries next to `p` 6;
   `after[other]` is only read.

## 10. Limits

| | |
|---|---|
| Content of one frame | 2^30 bytes |
| Transformed data of one frame | 2^31 bytes |
| Layers | 8 |
| Groups per kind | 256 |
| Size of a file | unlimited (frames are independent) |

## 11. Compatibility

The version nibble changes when old decoders could misread new files. Additions that old
decoders do not know set a flag bit, and only in frames that use them:

| Flag | Needed since | Meaning |
|---|---|---|
| bit 2 | Scheat 1.2 | layers 4 and 5; typically archives with programs or with large binary data |
| bit 3 | Scheat 1.3 | layer 6 and segments of machine code; typically archives with ARM64 programs, or with any programs at levels 6-9 |
| bit 4 | Scheat 1.5 | sorted text and codecs 5-7; all archives of levels 6-9 |

Older versions refuse such a frame and say that it was written by a newer version. Every
decoder must read all files of older versions. Encoders are free to make different decisions;
the encoders in this repository nevertheless produce identical output, which the test vectors
verify.
