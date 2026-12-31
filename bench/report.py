"""Turns bench/results.json into docs/BENCHMARKS.md. Called by bench.py report."""

RIVALS = ["gzip -9", "lz4 -12", "bzip2 -9", "zstd -3", "zstd -19", "zstd -22 long", "brotli -11", "xz -9e", "7z LZMA2 ultra", "7z PPMd ultra", "rar -m5", "bzip3", "zpaq -m5"]
OURS = [f"scheat -{l}" for l in range(10)]
CATEGORIES = [("office", "Office (DOCX, XLSX, PPTX)"), ("office-old", "Old Office (DOC, XLS, PPT)"), ("pdf", "PDF"), ("png", "PNG"), ("photo-jpeg", "JPEG photos"),
              ("source", "Source code (tar)"), ("program", "Programs (Linux, Windows, macOS)"), ("logs", "Log files"), ("data", "CSV, JSON, SQLite, 3D models"),
              ("audio-wav", "WAV speech"), ("compressed-media", "MP3")]

def mb(n):
    return f"{n / 1e6:.2f}" if n < 1e8 else f"{n / 1e6:.1f}"

def table(head, rows, align=None):
    align = align or [":--"] + ["--:"] * (len(head) - 1)
    return "\n".join(["| " + " | ".join(head) + " |", "|" + "|".join(align) + "|"] + ["| " + " | ".join(str(c) for c in r) + " |" for r in rows])

def write(r, programs, path):
    files, sizes, speed = r["files"], r["sizes"], r["speed"]
    silesia = sorted(f for f in files if f.startswith("silesia/"))
    every = sorted(f for f in files if f.startswith("everyday/"))
    total = lambda p, fs: sum(sizes[p][f] for f in fs)
    out = []
    w = out.append
    w("# Benchmarks\n")
    w("Every number on this page was measured with [`bench/bench.py`](../bench/bench.py); none is copied from elsewhere. "
      "Every archive was decompressed and compared with the original.\n")
    w("**In short:** Scheat trades speed for size. Its strength is data that other programs cannot compress because it is already compressed inside "
      "(Office, PDF, PNG, JPEG). It is *not* the right tool if you need hundreds of megabytes per second; use zstd or lz4 for that.\n")

    # ---------------- everyday files
    n = sum(files[f] for f in every)
    w(f"## Everyday files\n\n{len(every)} public files, {mb(n)} MB, listed in [`bench/corpus.txt`](../bench/corpus.txt). "
      "**None of them was used while Scheat was developed or tuned.** Every file is compressed on its own. The table shows the compressed size in percent of the original (smaller is better).\n")
    cols = ["zstd -19", "brotli -11", "xz -9e", "7z PPMd ultra", "rar -m5", "zpaq -m5", "scheat -5", "scheat -7", "scheat -9"]
    rows = []
    for cat, title in CATEGORIES:
        fs = [f for f in every if f.split("/")[1] == cat]
        if not fs:
            continue
        size = sum(files[f] for f in fs)
        v = [100 * total(p, fs) / size for p in cols]
        best = min(v)
        rows.append([title, len(fs), mb(size)] + [f"**{x:.1f}**" if x < best + 0.05 else f"{x:.1f}" for x in v])
    v = [100 * total(p, every) / n for p in cols]
    rows.append(["**All files**", len(every), mb(n)] + [f"**{x:.1f}**" if x < min(v) + 0.05 else f"{x:.1f}" for x in v])
    w(table(["Kind", "Files", "MB"] + cols, rows))

    # ---------------- Silesia
    n = sum(files[f] for f in silesia)
    w(f"\n## Silesia corpus\n\nThe usual reference set for general purpose compressors: 12 files, {mb(n)} MB. Total compressed size, every file on its own.\n")
    w("> Four of these files (`nci`, `webster`, `samba`, `ooffice`) influenced design decisions in Scheat, so expect it to look slightly better here than on unknown data. "
      "The table above does not have this problem.\n")
    rows = sorted(([p, total(p, silesia)] for p in RIVALS + OURS), key=lambda x: x[1])
    w(table(["Program", "Bytes", "% of original"], [[f"**{p}**" if p.startswith("scheat") else p, f"{b:,}", f"{100 * b / n:.2f}"] for p, b in rows]))
    w("\nPer file (bytes):\n")
    cols = ["xz -9e", "7z PPMd ultra", "rar -m5", "zpaq -m5", "scheat -5", "scheat -7", "scheat -9"]
    rows = []
    for f in silesia:
        b = min(sizes[p][f] for p in cols)
        rows.append([f.split("/")[1], f"{files[f]:,}"] + [f"**{sizes[p][f]:,}**" if sizes[p][f] == b else f"{sizes[p][f]:,}" for p in cols])
    w(table(["File", "Original"] + cols, rows))

    # ---------------- speed
    if speed:
        s0 = next(iter(speed.values()))
        names = ", ".join(x.split("/")[1] for x in s0["set"].split(","))
        w(f"\n## Speed and memory\n\nOne thread, {mb(s0['bytes'])} MB ({names}), wall-clock time including program start. "
          "Scheat, zstd, xz and 7-Zip can also use several threads. Real speed depends on the data: images and sound decompress faster than text at levels 6-9.\n")
        rows = []
        for p in RIVALS + OURS:
            if p in speed:
                x = speed[p]
                size = sum(sizes[p][f] for f in x["set"].split(","))
                rows.append([f"**{p}**" if p.startswith("scheat") else p, f"{100 * size / x['bytes']:.2f}", f"{x['compress']:.2f}", f"{x['decompress']:.2f}", f"{x['compress_mem']:.0f}", f"{x['decompress_mem']:.0f}"])
        w(table(["Program", "Size %", "Compress MB/s", "Decompress MB/s", "Compress MiB", "Decompress MiB"], rows))

    # ---------------- where Scheat loses
    w("\n## Where Scheat loses\n")
    lost = {}
    for ours in ("scheat -9", "scheat -7", "scheat -5"):
        rivals = [p for p in RIVALS if p != "zpaq -m5" or ours != "scheat -5"]
        lost[ours] = [(f, min((sizes[p][f], p) for p in rivals)) for f in silesia + every if min(sizes[p][f] for p in rivals) < sizes[ours][f]]
    all_n = len(silesia + every)
    for ours, l in lost.items():
        w(f"- **{ours}** gives the smallest file for {all_n - len(l)} of {all_n} files" + (" (zpaq, which is as slow as level 9, not counted)." if ours == "scheat -5" else "."))
    rows = []
    for f, (b, p) in sorted(lost["scheat -9"], key=lambda x: sizes["scheat -9"][x[0]] / x[1][0], reverse=True):
        rows.append(["/".join(f.split("/")[1:]), f"{files[f]:,}", f"{sizes['scheat -9'][f]:,}", f"{b:,}", p, f"+{100 * sizes['scheat -9'][f] / b - 100:.1f} %"])
    if rows:
        w("\nAll files that another program compresses better than level 9:\n")
        w(table(["File", "Original", "scheat -9", "Best other", "Program", "Scheat is larger by"], rows))
    w("""
Also keep in mind:

- **Decompression at levels 6-9 takes as long as compression.** That is inherent to context mixing. Archives that are read often should use
  level 5 or below.
- **MP3, MP4, AAC, WebP and other modern media** cannot be reduced noticeably; Scheat stores them almost unchanged.
- **Specialised programs can be better in their field**, for example OptimFROG for audio, or JPEG XL if a photo may change its format. PAQ8 and cmix reach
  smaller sizes than level 9 and need many times longer.
""")
    # ---------------- method
    w("## Method\n")
    sysinfo = r.get("system", {})
    w(f"- **Machine:** {sysinfo.get('cpu', '?')}, {sysinfo.get('os', '?')}. A virtual machine with 4 virtual CPUs; absolute speeds will differ on yours, the order should not.")
    w("- **Sizes** are exact file sizes of the archives, including headers. **Speed** was measured with nothing else running, once per program.")
    w("- **Settings:** the strongest usual setting of every program plus some fast ones. The exact commands are in `PROGRAMS` in `bench/bench.py`.")
    w("- **Fairness:** corpora are downloaded from fixed versions, so anyone can repeat the measurements:\n")
    w("```sh\ncmake -S c -B c/build && cmake --build c/build --parallel\npython3 bench/bench.py fetch\npython3 bench/bench.py sizes      # hours, runs in parallel\npython3 bench/bench.py speed      # on an idle machine\npython3 bench/bench.py report\n```\n")
    if r.get("versions"):
        w("<details><summary>Program versions</summary>\n")
        w(table(["Program", "Version"], [[p, v] for p, v in r["versions"].items() if not p.startswith("scheat") or p == "scheat -9"], [":--", ":--"]))
        w("\n</details>")
    # the chart in the README: categories where Scheat was used on single files
    import chart
    rows = []
    for cat, title in CATEGORIES:
        fs = [f for f in every if f.split("/")[1] == cat]
        size = sum(files[f] for f in fs)
        rows.append((title.split(" (Linux")[0], 100 * min(total(p, fs) for p in RIVALS) / size, 100 * total("scheat -9", fs) / size))
    images = path.parent / "images"
    images.mkdir(exist_ok=True)
    chart.draw(rows, images, "Compressed size in percent of the original", f"{len(every)} public files not used during development; smaller is better",
               ("scheat -9", f"best of {len(RIVALS)} other programs, chosen per category"))
    path.write_text("\n".join(out) + "\n")
    print("wrote", path)
