# Benchmarks

Every number on this page was measured with [`bench/bench.py`](../bench/bench.py); none is copied from elsewhere. Every archive was decompressed and compared with the original.

**In short:** Scheat trades speed for size. Its strength is data that other programs cannot compress because it is already compressed inside (Office, PDF, PNG, JPEG). It is *not* the right tool if you need hundreds of megabytes per second; use zstd or lz4 for that.

## Everyday files

86 public files, 127.1 MB, listed in [`bench/corpus.txt`](../bench/corpus.txt). **Scheat was not tuned for any of them.** One of them, `jq-macos-arm64`, showed before version 1.2 that Scheat took ARM code for x86 code and tables for sound. It served to find the cause; the rules that fix it were derived from other files. The selection is our own, though: it contains many of the file types that Scheat was made for. Every file is compressed on its own. The table shows the compressed size in percent of the original (smaller is better).

| Kind | Files | MB | zstd -19 | brotli -11 | xz -9e | 7z PPMd ultra | rar -m5 | zpaq -m5 | scheat -5 | scheat -7 | scheat -9 |
|:--|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|
| Office (DOCX, XLSX, PPTX) | 13 | 0.39 | 80.2 | 79.6 | 80.7 | 83.1 | 80.9 | 83.0 | 51.5 | 45.3 | **45.2** |
| Old Office (DOC, XLS, PPT) | 8 | 2.57 | 55.1 | 54.6 | 53.7 | 58.1 | 57.3 | 52.0 | 51.3 | 47.7 | **47.6** |
| PDF | 15 | 1.22 | 89.0 | 88.3 | 89.1 | 91.2 | 89.6 | 89.1 | 66.8 | 57.7 | **56.1** |
| PNG | 11 | 6.60 | 94.5 | 93.8 | 94.1 | 95.3 | 94.8 | 93.4 | 85.2 | 82.9 | **82.8** |
| JPEG photos | 14 | 4.95 | 95.9 | 95.7 | 96.1 | 96.0 | 96.1 | 94.3 | 73.6 | **73.5** | **73.5** |
| Source code (tar) | 2 | 20.52 | 16.9 | 16.4 | 16.4 | 14.9 | 17.6 | 12.6 | 17.1 | 12.0 | **11.5** |
| Programs (Linux, Windows, macOS) | 3 | 4.11 | 33.5 | 31.6 | 30.5 | 33.7 | 32.2 | 26.8 | 27.6 | 22.2 | **21.9** |
| Log files | 8 | 2.69 | 7.5 | 6.9 | 6.9 | 7.0 | 8.8 | 5.4 | 7.0 | 4.7 | **4.6** |
| CSV, JSON, SQLite, 3D models | 8 | 75.14 | 31.1 | 27.2 | 25.7 | 33.8 | 30.7 | 22.1 | 26.5 | 22.0 | **21.4** |
| WAV speech | 2 | 8.80 | 59.5 | 51.9 | 50.4 | 41.8 | 47.8 | 41.7 | 33.2 | **33.1** | **33.1** |
| MP3 | 2 | 0.06 | 74.7 | 74.3 | 75.1 | 76.1 | 75.6 | 77.5 | 74.6 | **73.9** | **73.8** |
| **All files** | 86 | 127.1 | 37.4 | 34.4 | 33.3 | 37.6 | 36.5 | 29.7 | 30.9 | 26.9 | **26.4** |

## Whole applications

4 applications as they are installed, 798.7 MB in 9,707 files, compressed as directories. They were picked once for this comparison, **not used during development**, and none was left out. Two of them share code with programs that were: Node.js contains V8, as Chromium does, and the Rust compiler contains LLVM, in other versions or for other systems. Here every program may use all 4 processors, and 7-Zip and RAR may use their large dictionaries. Sizes in MB; time and the highest memory use over all applications.

| Program | Node.js (Windows, x64) | Node.js (macOS, ARM64) | Qt for Python (Windows, x64) | Rust compiler (Linux, x64) | Total | % | Compress s | Decompress s | Compress MiB | Decompress MiB |
|:--|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|
| **scheat -7** | 17.25 | 19.68 | 29.65 | 54.28 | 120.9 | 15.1 | 282 | 234 | 1553 | 1235 |
| zpaq -m5 | 19.36 | 21.49 | 39.80 | 67.99 | 148.6 | 18.6 | 923 | 923 | 3361 | 3182 |
| **scheat -5** | 21.48 | 24.49 | 38.68 | 66.77 | 151.4 | 19.0 | 137 | 10 | 1097 | 633 |
| 7z -mx=9 -md=512m | 21.29 | 23.65 | 43.50 | 65.38 | 153.8 | 19.3 | 217 | 8 | 1695 | 220 |
| 7z -mx=9 | 21.29 | 23.68 | 43.58 | 68.72 | 157.3 | 19.7 | 236 | 9 | 801 | 223 |
| xz -9e | 22.52 | 24.61 | 45.30 | 75.79 | 168.2 | 21.1 | 449 | 8 | 1734 | 487 |
| **scheat -3** | 24.10 | 27.89 | 43.48 | 79.25 | 174.7 | 21.9 | 78 | 12 | 403 | 237 |
| zstd -19 --long=27 | 25.13 | 28.32 | 50.23 | 83.79 | 187.5 | 23.5 | 155 | 1 | 731 | 197 |
| rar -m5 -md512m | 27.30 | 40.35 | 58.29 | 78.29 | 204.2 | 25.6 | 55 | 4 | 2375 | 197 |

## Silesia corpus

The usual reference set for general purpose compressors: 12 files, 211.9 MB. Total compressed size, every file on its own.

> Most of these files influenced design decisions in Scheat, so expect it to look slightly better here than on unknown data. The tables above do not have this problem.

| Program | Bytes | % of original |
|:--|--:|--:|
| **scheat -9** | 35,402,736 | 16.70 |
| **scheat -8** | 36,569,607 | 17.25 |
| **scheat -7** | 36,904,427 | 17.41 |
| **scheat -6** | 38,292,311 | 18.07 |
| zpaq -m5 | 39,113,069 | 18.45 |
| **scheat -5** | 44,807,506 | 21.14 |
| bzip3 | 46,426,615 | 21.91 |
| **scheat -4** | 46,603,188 | 21.99 |
| 7z PPMd ultra | 47,684,664 | 22.50 |
| xz -9e | 48,456,004 | 22.86 |
| 7z LZMA2 ultra | 48,757,480 | 23.01 |
| brotli -11 | 49,564,563 | 23.39 |
| **scheat -3** | 51,658,124 | 24.37 |
| zstd -22 long | 52,522,343 | 24.78 |
| zstd -19 | 53,024,573 | 25.02 |
| rar -m5 | 53,118,396 | 25.06 |
| bzip2 -9 | 54,506,769 | 25.72 |
| **scheat -2** | 56,960,002 | 26.88 |
| **scheat -1** | 64,890,845 | 30.62 |
| zstd -3 | 66,547,664 | 31.40 |
| gzip -9 | 67,631,990 | 31.91 |
| lz4 -12 | 77,372,720 | 36.51 |
| **scheat -0** | 211,938,880 | 100.00 |

Per file (bytes):

| File | Original | xz -9e | 7z PPMd ultra | rar -m5 | zpaq -m5 | scheat -5 | scheat -7 | scheat -9 |
|:--|--:|--:|--:|--:|--:|--:|--:|--:|
| dickens | 10,192,446 | 2,831,212 | 2,280,125 | 3,032,351 | 2,094,787 | 2,803,760 | 2,204,152 | **2,090,663** |
| mozilla | 51,220,480 | 13,376,240 | 15,911,902 | 15,148,330 | 12,041,099 | 12,163,639 | 10,392,089 | **9,817,112** |
| mr | 9,970,564 | 2,751,892 | 2,320,767 | 2,769,925 | 2,181,349 | 1,729,915 | 1,725,087 | **1,725,084** |
| nci | 33,553,445 | 1,449,272 | 1,484,569 | 1,858,761 | 1,251,149 | 1,501,726 | 1,153,729 | **1,070,743** |
| ooffice | 6,152,192 | 2,427,224 | 2,496,139 | 2,302,341 | 1,766,594 | 2,050,321 | 1,609,530 | **1,561,075** |
| osdb | 10,085,684 | 2,844,556 | 2,384,175 | 3,236,993 | 2,204,782 | 2,849,264 | 2,265,632 | **2,178,809** |
| reymont | 6,627,202 | 1,315,592 | 1,054,299 | 1,444,845 | 956,543 | 1,304,127 | 985,734 | **936,772** |
| samba | 21,606,400 | 3,739,524 | 3,815,315 | 4,106,517 | 3,053,862 | 3,505,100 | 2,808,130 | **2,693,886** |
| sao | 7,251,944 | 4,425,664 | 4,783,825 | 5,542,622 | 3,899,298 | 4,397,236 | 3,774,800 | **3,755,269** |
| webster | 41,458,703 | 8,368,672 | 6,942,891 | 9,030,412 | **5,666,876** | 8,485,840 | 6,084,120 | 5,688,559 |
| x-ray | 8,474,240 | 4,491,264 | 3,850,893 | 4,160,638 | 3,669,743 | 3,576,072 | 3,573,171 | **3,572,999** |
| xml | 5,345,280 | 434,892 | 359,764 | 484,661 | 326,987 | 440,506 | 328,253 | **311,765** |

## Speed and memory

One thread, 31.78 MB (dickens, ooffice, osdb, xml), wall-clock time including program start. At levels 1-5, Scheat decompresses its result and compares it with the original before it reports success; this is included. Scheat, zstd, xz and 7-Zip can also use several threads. Real speed depends on the data: at level 6, prose and databases are several times as fast as programs, and at levels 7-9, images, sound and tables are the fastest.

| Program | Size % | Compress MB/s | Decompress MB/s | Compress MiB | Decompress MiB |
|:--|--:|--:|--:|--:|--:|
| gzip -9 | 35.63 | 16.85 | 170.97 | < 25 | < 25 |
| lz4 -12 | 39.78 | 18.47 | 698.12 | < 25 | < 25 |
| bzip2 -9 | 28.03 | 15.70 | 28.28 | < 25 | < 25 |
| zstd -3 | 34.49 | 188.62 | 647.60 | < 25 | < 25 |
| zstd -19 | 28.33 | 2.19 | 466.23 | 97 | < 25 |
| zstd -22 long | 28.32 | 1.99 | 520.86 | 274 | < 25 |
| brotli -11 | 26.92 | 0.59 | 288.34 | 132 | < 25 |
| xz -9e | 26.87 | 1.58 | 75.70 | 153 | < 25 |
| 7z LZMA2 ultra | 26.95 | 2.15 | 77.75 | 126 | < 25 |
| 7z PPMd ultra | 23.67 | 4.66 | 4.44 | 247 | 246 |
| rar -m5 | 28.50 | 4.36 | 205.64 | 321 | < 25 |
| bzip3 | 23.38 | 10.69 | 10.15 | 283 | 283 |
| zpaq -m5 | 20.12 | 0.49 | 0.50 | 304 | 303 |
| **scheat -0** | 100.00 | 489.47 | 621.60 | 31 | < 25 |
| **scheat -1** | 34.58 | 16.29 | 35.65 | 44 | 30 |
| **scheat -2** | 31.15 | 10.55 | 39.57 | 56 | 30 |
| **scheat -3** | 29.57 | 4.87 | 41.75 | 81 | < 25 |
| **scheat -4** | 26.42 | 2.72 | 43.12 | 121 | < 25 |
| **scheat -5** | 25.63 | 2.11 | 44.63 | 124 | < 25 |
| **scheat -6** | 20.58 | 2.88 | 3.90 | 271 | 264 |
| **scheat -7** | 20.17 | 0.97 | 0.96 | 402 | 397 |
| **scheat -8** | 19.77 | 0.99 | 0.98 | 725 | 720 |
| **scheat -9** | 19.33 | 0.82 | 0.83 | 964 | 948 |

## Where Scheat loses

- **scheat -9** gives the smallest file for 96 of 98 files.
- **scheat -7** gives the smallest file for 89 of 98 files.
- **scheat -5** gives the smallest file for 55 of 98 files (zpaq, which is as slow as level 9, not counted).
- Of the applications, another program (zpaq not counted) compresses these better than level 5: Node.js (Windows, x64) (7z -mx=9, 0.9 %); Node.js (macOS, ARM64) (7z -mx=9 -md=512m, 3.4 %); Rust compiler (Linux, x64) (7z -mx=9 -md=512m, 2.1 %).

All files that another program compresses better than level 9:

| File | Original | scheat -9 | Best other | Program | Scheat is larger by |
|:--|--:|--:|--:|--:|--:|
| webster | 41,458,703 | 5,688,559 | 5,666,876 | zpaq -m5 | +0.4 % |
| png/AnisotropyBarnLamp_basecolor.png | 3,634,673 | 3,634,698 | 3,632,337 | zpaq -m5 | +0.1 % |

Also keep in mind:

- **On ordinary data, the fast levels are no match for zstd.** In the speed test, `scheat -1` reaches 34.6 % at 16 MB/s and 36 MB/s back, `zstd -3` 34.5 % at 189 MB/s and 648 MB/s back. Levels 2 and 3 pay off for files that Scheat can look into; level 1 cannot do even that.
- **Decompression at levels 6-9 takes as long as compression.** That is inherent to context mixing; only prose and databases at level 6 are an exception.
  Archives that are read often should use level 5 or below.
- **MP3, MP4, AAC, WebP and other modern media** cannot be reduced noticeably; Scheat stores them almost unchanged.
- **Specialised programs can be better in their field**, for example OptimFROG for audio, or JPEG XL if a photo may change its format. PAQ8 and cmix reach
  smaller sizes than level 9 and need many times longer.

## Method

- **Machine:** Intel(R) Xeon(R) Processor @ 2.30GHz, Linux-6.18.44-fc-v5796-x86_64-with-glibc2.39. A virtual machine with 4 virtual CPUs; absolute speeds will differ on yours, the order should not.
- **Sizes** are exact file sizes of the archives, including headers. **Speed** was measured with nothing else running, in two rounds over all programs; the better time of each counts, because other users of the same computer disturb the measurements. Levels 6-9 were measured again for version 1.5, on the same computer; the other rows are those of version 1.4, because nothing changed there.
- **Settings:** the strongest usual setting of every program plus some fast ones. The exact commands are in `PROGRAMS` in `bench/bench.py`.
- **Fairness:** corpora are downloaded from fixed versions, so anyone can repeat the measurements:

```sh
cmake -S c -B c/build && cmake --build c/build --parallel
python3 bench/bench.py fetch
python3 bench/bench.py sizes      # hours, runs in parallel
python3 bench/bench.py speed      # on an idle machine
python3 bench/bench.py apps       # the same
python3 bench/bench.py report
```

<details><summary>Program versions</summary>

| Program | Version |
|:--|:--|
| 7z LZMA2 ultra | 7-Zip 23.01 (x64) : Copyright (c) 1999-2023 Igor Pavlov : 2023-06-20 |
| 7z PPMd ultra | 7-Zip 23.01 (x64) : Copyright (c) 1999-2023 Igor Pavlov : 2023-06-20 |
| brotli -11 | brotli 1.1.0 |
| bzip2 -9 | bzip2, a block-sorting file compressor.  Version 1.0.8, 13-Jul-2019. |
| bzip3 | bzip3 1.4.0 |
| gzip -9 | gzip 1.12 |
| lz4 -12 | *** LZ4 command line interface 64-bits v1.9.4, by Yann Collet *** |
| rar -m5 | RAR 7.00   Copyright (c) 1993-2024 Alexander Roshal   26 Feb 2024 |
| scheat -9 | scheat 1.5.0 |
| xz -9e | xz (XZ Utils) 5.4.5 |
| zpaq -m5 | zpaq v7.15 journaling archiver, compiled Jan  5 2021 |
| zstd -19 | *** Zstandard CLI (64-bit) v1.5.5, by Yann Collet *** |
| zstd -22 long | *** Zstandard CLI (64-bit) v1.5.5, by Yann Collet *** |
| zstd -3 | *** Zstandard CLI (64-bit) v1.5.5, by Yann Collet *** |

</details>
