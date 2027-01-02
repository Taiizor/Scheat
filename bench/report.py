"""Turns bench/results.json into docs/BENCHMARKS.md. Called by bench.py report."""
import math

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
    floor = 5 * math.ceil((r.get("memory_floor", 0) + 1) / 5)
    mem = lambda v: f"{v:.0f}" if v > floor else f"< {floor}"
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
      "**Scheat was not tuned for any of them.** One of them, `jq-macos-arm64`, showed before version 1.2 that Scheat took ARM code for x86 code and tables for sound. "
      "It served to find the cause; the rules that fix it were derived from other files. The selection is our own, though: it contains many of the "
      "file types that Scheat was made for. Every file is compressed on its own. The table shows the compressed size in percent of the original (smaller is better).\n")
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

    # ---------------- whole applications
    apps = r.get("apps", {})
    if apps:
        n = sum(a["bytes"] for a in apps.values())
        w(f"\n## Whole applications\n\n{len(apps)} applications as they are installed, {mb(n)} MB in {sum(a['files'] for a in apps.values()):,} files, compressed as directories. "
          "They were picked once for this comparison, **not used during development**, and none was left out. Two of them share code with programs that were: "
          "Node.js contains V8, as Chromium does, and the Rust compiler contains LLVM, in other versions or for other systems. Here every program may use all 4 processors, and 7-Zip and RAR "
          "may use their large dictionaries. Sizes in MB; time and the highest memory use over all applications.\n")
        rows = []
        for p in next(iter(apps.values()))["results"]:
            v = [a["results"][p] for a in apps.values()]
            size = sum(x["size"] for x in v)
            rows.append((size, [f"**{p}**" if p.startswith("scheat") else p] + [mb(x["size"]) for x in v] + [f"{mb(size)}", f"{100 * size / n:.1f}"] +
                         [f"{sum(x[k] for x in v):.0f}" for k in ("compress", "decompress")] + [f"{max(x[k] for x in v):.0f}" for k in ("compress_mem", "decompress_mem")]))
        w(table(["Program"] + list(apps) + ["Total", "%", "Compress s", "Decompress s", "Compress MiB", "Decompress MiB"], [x for _, x in sorted(rows, key=lambda x: x[0])]))

    # ---------------- Silesia
    n = sum(files[f] for f in silesia)
    w(f"\n## Silesia corpus\n\nThe usual reference set for general purpose compressors: 12 files, {mb(n)} MB. Total compressed size, every file on its own.\n")
    w("> Most of these files influenced design decisions in Scheat, so expect it to look slightly better here than on unknown data. "
      "The tables above do not have this problem.\n")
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
          "At levels 1-5, Scheat decompresses its result and compares it with the original before it reports success; this is included. "
          "Scheat, zstd, xz and 7-Zip can also use several threads. Real speed depends on the data: at level 6, prose and databases are several times as fast as programs, and at levels 7-9, images, sound and tables are the fastest.\n")
        rows = []
        for p in RIVALS + OURS:
            if p in speed:
                x = speed[p]
                size = sum(sizes[p][f] for f in x["set"].split(","))
                rows.append([f"**{p}**" if p.startswith("scheat") else p, f"{100 * size / x['bytes']:.2f}", f"{x['compress']:.2f}", f"{x['decompress']:.2f}", mem(x["compress_mem"]), mem(x["decompress_mem"])])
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
    def smaller(ours):
        return [f"{name} ({p}, {100 - 100 * b / a['results'][ours]['size']:.1f} %)" for name, a in apps.items()
                for b, p in [min((x["size"], p) for p, x in a["results"].items() if not p.startswith(("scheat", "zpaq")))] if b < a["results"][ours]["size"]]
    if apps and smaller("scheat -5"):
        w(f"- Of the applications, another program (zpaq not counted) compresses these better than level 5: {'; '.join(smaller('scheat -5'))}.")
    rows = []
    for f, (b, p) in sorted(lost["scheat -9"], key=lambda x: sizes["scheat -9"][x[0]] / x[1][0], reverse=True):
        rows.append(["/".join(f.split("/")[1:]), f"{files[f]:,}", f"{sizes['scheat -9'][f]:,}", f"{b:,}", p, f"+{100 * sizes['scheat -9'][f] / b - 100:.1f} %"])
    if rows:
        w("\nAll files that another program compresses better than level 9:\n")
        w(table(["File", "Original", "scheat -9", "Best other", "Program", "Scheat is larger by"], rows))
    w("\nAlso keep in mind:\n")
    if all(p in speed for p in ("scheat -1", "zstd -3", "scheat -3", "zstd -19")):
        def at(p):
            x = speed[p]
            return f"{100 * sum(sizes[p][f] for f in x['set'].split(',')) / x['bytes']:.1f} % at {x['compress']:.0f} MB/s and {x['decompress']:.0f} MB/s back"
        w(f"- **On ordinary data, the fast levels are no match for zstd.** In the speed test, `scheat -1` reaches {at('scheat -1')}, `zstd -3` {at('zstd -3')}. "
          "Levels 2 and 3 pay off for files that Scheat can look into; level 1 cannot do even that.")
    w("""\
- **Decompression at levels 6-9 takes as long as compression.** That is inherent to context mixing; only prose and databases at level 6 are an exception.
  Archives that are read often should use level 5 or below.
- **MP3, MP4, AAC, WebP and other modern media** cannot be reduced noticeably; Scheat stores them almost unchanged.
- **Specialised programs can be better in their field**, for example OptimFROG for audio, or JPEG XL if a photo may change its format. PAQ8 and cmix reach
  smaller sizes than level 9 and need many times longer.
""")
    # ---------------- method
    w("## Method\n")
    sysinfo = r.get("system", {})
    w(f"- **Machine:** {sysinfo.get('cpu', '?')}, {sysinfo.get('os', '?')}. A virtual machine with 4 virtual CPUs; absolute speeds will differ on yours, the order should not.")
    w("- **Sizes** are exact file sizes of the archives, including headers. **Speed** was measured with nothing else running, in two rounds over all programs; the better time of each counts, because other users of the same computer disturb the measurements. Levels 6-9 were measured again for version 1.5, on the same computer; the other rows are those of version 1.4, because nothing changed there.")
    w("- **Settings:** the strongest usual setting of every program plus some fast ones. The exact commands are in `PROGRAMS` in `bench/bench.py`.")
    w("- **Fairness:** corpora are downloaded from fixed versions, so anyone can repeat the measurements:\n")
    w("```sh\ncmake -S c -B c/build && cmake --build c/build --parallel\npython3 bench/bench.py fetch\npython3 bench/bench.py sizes      # hours, runs in parallel\npython3 bench/bench.py speed      # on an idle machine\npython3 bench/bench.py apps       # the same\npython3 bench/bench.py report\n```\n")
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
    chart.draw(rows, images, "Compressed size in percent of the original", f"{len(every)} public files that Scheat was not tuned for; smaller is better",
               ("scheat -9", f"best of {len(RIVALS)} other programs, chosen per category"))
    path.write_text("\n".join(out) + "\n")
    print("wrote", path)
    for lang, name in (("en", "README.md"), ("tr", "README.tr.md")):
        readme(r, path.parent.parent / name, lang)

TEXT = {
    "en": {
        "alt": "Chart: compressed size of everyday files, scheat -9 next to the best other program",
        "summary": "On {n} public files ({mb} MB) that Scheat was not tuned for, `scheat -9` needs **{d9} space** than the best of "
                   "{rivals} other programs ({best}). The default level 5, which unpacks about {faster} times as fast as either, needs {d5} than the best of the rest "
                   "({rest}).{apps} [All numbers, the method, and where Scheat loses](docs/BENCHMARKS.md)",
        "apps": " For {n} whole applications ({mb} MB), level 5 needs {d5} space than the best of two 7-Zip settings, and level 7 {d7}.",
        "less": "{:.0f} % less", "more": "{:.0f} % more",
        "head": ["Level", "Good for", "Size", "Compress", "Decompress", "Memory"],
        "use": ["storing, with checksum and directory", "the fastest; never looks inside files", "fast, looks inside files", "daily backups", "a bit smaller",
                "**default**: usually smaller than xz and 7-Zip, unpacks quickly", "archives on a smaller time budget; fast with prose and databases", "archives", "long-term archives", "the smallest result, patience required"],
        "note": "Size in percent of the original, MB/s with one thread, for {files} ({mb} MB) on a virtual server; for comparison, `xz -9e`: {xz}. Levels 1-5 include "
                "decompressing and comparing the result. Office files, PDFs and pictures gain far more than these files. Larger inputs use several threads."},
    "tr": {
        "alt": "Grafik: günlük dosyaların sıkışmış boyutu, scheat -9 ve diğer programların en iyisi",
        "summary": "Scheat'in ayarlanmasında kullanılmamış {n} açık dosyada ({mb} MB) `scheat -9`, diğer {rivals} programın en iyisinden ({best}) **{d9} yer** kaplıyor. "
                   "İkisinden de yaklaşık {faster} kat hızlı açılan varsayılan 5. düzey ise geri kalanların en iyisinden ({rest}) {d5} yer kaplıyor.{apps} [Bütün sayılar, yöntem ve Scheat'in kaybettiği yerler](docs/BENCHMARKS.md)",
        "apps": " Bütün hâlindeki {n} uygulamada ({mb} MB) 5. düzey, iki 7-Zip ayarının en iyisinden {d5}, 7. düzey ise {d7} yer kaplıyor.",
        "less": "%{:.0f} daha az", "more": "%{:.0f} daha çok",
        "head": ["Düzey", "Ne için?", "Boyut", "Sıkıştırma", "Açma", "Bellek"],
        "use": ["yalnız saklama; sağlama değeri ve klasör desteğiyle", "en hızlısı; dosyaların içine bakmaz", "hızlı, dosyaların içine bakar", "günlük yedekler", "biraz daha küçük",
                "**varsayılan**: çoğunlukla xz ve 7-Zip'ten küçük, hızlı açılır", "süresi kısıtlı arşivler; düz metin ve veritabanlarında hızlı", "arşivler", "uzun süreli arşivler", "en küçük sonuç, sabır ister"],
        "note": "Boyut özgün hâlin yüzdesi, hızlar tek iş parçacığıyla MB/sn; {files} dosyalarında ({mb} MB), sanal bir sunucuda ölçüldü. Karşılaştırma için `xz -9e`: {xz}. "
                "1-5. düzeylere sonucu açıp karşılaştırma da dâhildir. Office, PDF ve resim dosyalarında kazanç bu dosyalardan çok daha büyüktür. Büyük girdilerde birden çok iş parçacığı kullanılır."}}

def readme(r, path, lang):
    """Replaces the measured parts of a README, between <!-- bench:x --> and <!-- /bench:x -->."""
    t, files, sizes, speed = TEXT[lang], r["files"], r["sizes"], r["speed"]
    every = [f for f in files if f.startswith("everyday/")]
    total = lambda p: sum(sizes[p][f] for f in every)
    best, rest = sorted(RIVALS, key=total)[:2]
    def versus(p, q):
        d = 100 - 100 * total(p) / total(q)
        return t["less" if d >= 0 else "more"].format(abs(d))
    apps = r.get("apps", {})
    whole = lambda p: sum(a["results"][p]["size"] for a in apps.values())
    def than_7z(p):
        d = 100 - 100 * whole(p) / min(whole(q) for q in next(iter(apps.values()))["results"] if q.startswith("7z"))
        return t["less" if d >= 0 else "more"].format(abs(d))
    app_text = t["apps"].format(n=len(apps), mb=f"{sum(a['bytes'] for a in apps.values()) / 1e6:.0f}", d5=than_7z("scheat -5"), d7=than_7z("scheat -7")) if apps else ""
    faster = round(speed["scheat -5"]["decompress"] / max(speed[p]["decompress"] for p in ("scheat -9", best)) / 10) * 10 if speed else 0
    summary = ('<picture>\n  <source media="(prefers-color-scheme: dark)" srcset="docs/images/everyday-dark.svg">\n'
               f'  <img src="docs/images/everyday-light.svg" alt="{t["alt"]}">\n</picture>\n\n'
               + t["summary"].format(n=len(every), mb=f"{sum(files[f] for f in every) / 1e6:.0f}", d9=versus("scheat -9", best), d5=versus("scheat -5", rest), rest=f"`{rest}`", faster=faster,
                                     rivals=len(RIVALS), best=f"`{best}`", apps=app_text))
    parts = {"summary": summary}
    if all(p in speed for p in OURS):
        def cells(p):
            x = speed[p]
            size = 100 * sum(sizes[p][f] for f in x["set"].split(",")) / x["bytes"]
            digits = lambda v: f"{v:.0f}" if v >= 20 else f"{v:.1f}"
            return [f"{size:.1f} %" if lang == "en" else f"%{size:.1f}", digits(x["compress"]), digits(x["decompress"]), f"{max(x['compress_mem'], x['decompress_mem']):.0f} MiB"]
        x = speed["scheat -9"]
        c = cells("xz -9e")
        parts["levels"] = table(t["head"], [[l, t["use"][l]] + cells(p) for l, p in enumerate(OURS)], [":-:", ":--"] + ["--:"] * 4) + "\n\n" + \
            t["note"].format(files=", ".join(f"`{f.split('/')[1]}`" for f in x["set"].split(",")), mb=mb(x["bytes"]), xz=f"{c[0]}, {c[1]}, {c[2]}")
    s = path.read_text()
    for k, v in parts.items():
        a, b = f"<!-- bench:{k} -->", f"<!-- /bench:{k} -->"
        i, j = s.index(a) + len(a), s.index(b)
        s = s[:i] + "\n" + v + "\n" + s[j:]
    path.write_text(s)
