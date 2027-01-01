#!/usr/bin/env python3
"""The Scheat benchmark. Standard library only.

  bench.py fetch                    download the corpora into bench/corpus
  bench.py sizes  [-j N]            compressed sizes of every file with every program
  bench.py speed  [--set NAME]      time and memory, one program at a time, one thread
  bench.py apps                     whole applications with all processors: sizes, time, memory
  bench.py report                   write docs/BENCHMARKS.md from the results

Results are kept in bench/results.json; finished measurements are not repeated
(delete the file to start over). With --again, speed and apps measure everything
once more and keep the better time of each program, because other users of a
shared computer disturb the measurements. Every single result is decompressed and
compared with the original. See docs/BENCHMARKS.md for the method and its limits.
"""
import argparse, concurrent.futures as cf, filecmp, gzip, hashlib, json, os, platform, re
import shutil, subprocess, sys, tarfile, tempfile, time, urllib.request, zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
CORPUS, RESULTS = HERE / "corpus", HERE / "results.json"
SCHEAT = os.environ.get("SCHEAT", str(HERE.parent / "c/build/scheat"))
RAW = "https://raw.githubusercontent.com/"
PLACES = {
    "pdfjs": RAW + "mozilla/pdf.js/ba31bdb1438e9a2a6e502bca744ab32a88872dd4/test/pdfs",
    "poi": RAW + "apache/poi/66a1e95e8f467db58ff934bae0223f661e66ad0d/test-data",
    "exif": RAW + "ianare/exif-samples/5332a9cf0220e9c6c93f88a187daa90808051e10/jpg",
    "skimage": RAW + "scikit-image/scikit-image/52119f7c079d200725812d32f4c8cfe7be1d2d74/src/_skimage2/data",
    "skimagedoc": RAW + "scikit-image/scikit-image/52119f7c079d200725812d32f4c8cfe7be1d2d74/doc/source/user_guide/data",
    "gltf": RAW + "KhronosGroup/glTF-Sample-Assets/6927e3f720516e33929f0361d564a2c075f4b3d2/Models",
    "loghub": RAW + "logpai/loghub/dd61d0952749ee7963bde24220d1be5ede023033",
    "plotly": RAW + "plotly/datasets/0c447c47b757ad74edecab31f0d72f849d2e67c2",
    "tikapdf": RAW + "apache/tika/547ce4af36acac6006c4112351d575ead0a45595/tika-parsers/tika-parsers-standard/tika-parsers-standard-modules/tika-parser-pdf-module/src/test/resources/test-documents",
    "tikamp3": RAW + "apache/tika/547ce4af36acac6006c4112351d575ead0a45595/tika-parsers/tika-parsers-ml/tika-transcribe-aws/src/test/resources/test-documents",
    "northwind": RAW + "jpwhite3/northwind-SQLite3/4f56e7f5906dfd23b25244c5bfe8fb5da6402efd",
    "ne": RAW + "nvkelso/natural-earth-vector/ca96624a56bd078437bca8184e78163e5039ad19",
    "vox": RAW + "voxserv/audio_quality_testing_samples/bbc4841fd1c8d89d2640288bca380db2169c622f",
}
SILESIA = "dickens mozilla mr nci ooffice osdb reymont samba sao webster xml x-ray".split()

# name: (compress, decompress, how to ask for the version). {i} input (when unpacking: only its name), {z} archive, {o} output
PROGRAMS = {
    "gzip -9": ("gzip -9c {i} >{z}", "gzip -dc {z} >{o}", "gzip --version"),
    "lz4 -12": ("lz4 -12 -q -c {i} >{z}", "lz4 -dq -c {z} >{o}", "lz4 --version"),
    "bzip2 -9": ("bzip2 -9c {i} >{z}", "bzip2 -dc {z} >{o}", "bzip2 --version </dev/null 2>&1"),
    "zstd -3": ("zstd -3 -T1 -qc {i} >{z}", "zstd -dqc {z} >{o}", "zstd --version"),
    "zstd -19": ("zstd -19 -T1 -qc {i} >{z}", "zstd -dqc {z} >{o}", "zstd --version"),
    "zstd -22 long": ("zstd --ultra -22 --long=27 -T1 -qc {i} >{z}", "zstd -dqc --long=27 {z} >{o}", "zstd --version"),
    "brotli -11": ("brotli -q 11 --lgwin=24 -c {i} >{z}", "brotli -dc {z} >{o}", "brotli --version"),
    "xz -9e": ("xz -9e -T1 -c {i} >{z}", "xz -dc -T1 {z} >{o}", "xz --version"),
    "7z LZMA2 ultra": ("7z a -t7z -m0=lzma2 -mx=9 -mmt=1 -bso0 -bsp0 {z} {i}", "7z e -so -mmt=1 -bsp0 {z} >{o} 2>/dev/null", "7z"),
    "7z PPMd ultra": ("7z a -t7z -m0=ppmd -mx=9 -mmt=1 -bso0 -bsp0 {z} {i}", "7z e -so -mmt=1 -bsp0 {z} >{o} 2>/dev/null", "7z"),
    "rar -m5": ("rar a -m5 -ma5 -md128m -mt1 -idq -ep {z} {i}", "rar p -inul -mt1 {z} >{o}", "rar"),
    "bzip3": ("bzip3 -b 64 -c {i} >{z}", "bzip3 -d -c {z} >{o}", "bzip3 --version 2>&1"),
    "zpaq -m5": ("zpaq a {z} {i} -m5 -t1 >/dev/null 2>&1", "zpaq x {z} {i} -to {o} -force -t1 >/dev/null 2>&1", "zpaq"),
}
EXT = {"7z LZMA2 ultra": ".7z", "7z PPMd ultra": ".7z", "rar -m5": ".rar", "zpaq -m5": ".zpaq"}
for _l in range(10):
    PROGRAMS[f"scheat -{_l}"] = (SCHEAT + f" c -{_l} -T1 -q -c {{i}} >{{z}}", SCHEAT + " d -T1 -q -c {z} >{o}", SCHEAT + " --version")


# Whole applications: address, SHA-256
APPS = {
    "Node.js (Windows, x64)": ("https://nodejs.org/dist/v22.11.0/node-v22.11.0-win-x64.zip", "905373a059aecaf7f48c1ce10ffbd5334457ca00f678747f19db5ea7d256c236"),
    "Qt for Python (Windows, x64)": ("https://files.pythonhosted.org/packages/6c/6f/bdc288149c92664a487816055ba55fa5884f1e07bc35b66c5d22530d0a6d/PySide6_Essentials-6.8.1-cp39-abi3-win_amd64.whl", "d5ed4ddb149f36d65bc49ae4260b2d213ee88b2d9a309012ae27f38158c2d1b6"),
    "Rust compiler (Linux, x64)": ("https://static.rust-lang.org/dist/rustc-1.83.0-x86_64-unknown-linux-gnu.tar.gz", "574eb335677bffa88e5b235139c7784cf1234648bbcf8b0f93c7124013868911"),
    "Node.js (macOS, ARM64)": ("https://nodejs.org/dist/v22.11.0/node-v22.11.0-darwin-arm64.tar.gz", "2e89afe6f4e3aa6c7e21c560d8a0453d84807e97850bbb819b998531a22bdfde"),
}
# {i} directory, {z} archive, {o} directory to extract to. Every program with all processors.
APP_PROGRAMS = {
    "zstd -19 --long=27": ("tar -cf - {i} | zstd -19 --long=27 -T0 -qc >{z}", "zstd -dqc --long=27 {z} | tar -xf - -C {o}"),
    "xz -9e": ("tar -cf - {i} | xz -9e -T0 -c >{z}", "xz -dc -T0 {z} | tar -xf - -C {o}"),
    "7z -mx=9": ("7z a -t7z -mx=9 -mmt=on -bso0 -bsp0 {z}.7z {i}", "7z x -bso0 -bsp0 -o{o} {z}.7z"),
    "7z -mx=9 -md=512m": ("7z a -t7z -mx=9 -md=512m -mmt=on -bso0 -bsp0 {z}.7z {i}", "7z x -bso0 -bsp0 -o{o} {z}.7z"),
    "rar -m5 -md512m": ("rar a -m5 -ma5 -md512m -r -idq {z}.rar {i}", "rar x -idq {z}.rar {o}/"),
    "zpaq -m5": ("zpaq a {z}.zpaq {i} -m5 >/dev/null 2>&1", "sh -c 'cd {o} && zpaq x {z}.zpaq >/dev/null 2>&1'"),
}
for _l in (3, 5, 7):
    APP_PROGRAMS[f"scheat -{_l}"] = (SCHEAT + f" c -{_l} -q -o {{z}} {{i}}", SCHEAT + " d -q -C {o} {z}")


def download(url, to):
    if to.exists():
        return
    to.parent.mkdir(parents=True, exist_ok=True)
    request = urllib.request.Request(url.replace(" ", "%20"), headers={"User-Agent": "benchmark"})
    with urllib.request.urlopen(request, timeout=120) as r:
        data = r.read()
    part = to.with_suffix(to.suffix + ".part")
    part.write_bytes(data)
    part.rename(to)


def fetch(_):
    todo = []
    for name in SILESIA:
        todo.append((RAW + f"MiloszKrajewski/SilesiaCorpus/3f3fa2cdbbb3795c903b74e774acb309e1360337/{name}.zip", CORPUS / "zip" / f"{name}.zip", "silesia"))
    for line in (HERE / "corpus.txt").read_text().splitlines():
        if line and line[0] != "#":
            cat, name, url, *op = line.split()
            url = re.sub(r"\{(\w+)\}", lambda m: PLACES[m[1]], url)
            todo.append((url, CORPUS / "everyday" / cat / name, op[0] if op else ""))
    def one(t):
        url, to, op = t
        try:
            if op == "silesia":
                target = CORPUS / "silesia" / to.stem
                if not target.exists():
                    download(url, to)
                    target.parent.mkdir(parents=True, exist_ok=True)
                    target.write_bytes(zipfile.ZipFile(to).read(to.stem))
            elif op == "gunzip":
                if not to.exists():
                    download(url, to.with_suffix(to.suffix + ".gz"))
                    to.write_bytes(gzip.decompress(to.with_suffix(to.suffix + ".gz").read_bytes()))
                    to.with_suffix(to.suffix + ".gz").unlink()
            else:
                download(url, to)
        except Exception as e:
            return f"{to.name}: {e}"
    with cf.ThreadPoolExecutor(8) as ex:
        bad = [r for r in ex.map(one, todo) if r]
    for name in APPS:
        unpack_app(name)
    print("\n".join(bad) if bad else "all files are there")
    return 1 if bad else 0



def unpack_app(name):
    """Downloads an application and unpacks its files; links are left out, not every program can store them."""
    url, digest = APPS[name]
    package, to = CORPUS / "zip" / url.split("/")[-1], CORPUS / "apps" / re.sub(r"\W+", "-", name).strip("-").lower()
    if to.exists():
        return to
    download(url, package)
    if hashlib.sha256(package.read_bytes()).hexdigest() != digest:
        sys.exit(f"{package} is not the expected file")
    part = to.with_suffix(".part")
    shutil.rmtree(part, ignore_errors=True)
    if tarfile.is_tarfile(package):
        with tarfile.open(package) as t:
            t.extractall(part, [m for m in t.getmembers() if m.isfile()], filter="data")
    else:
        with zipfile.ZipFile(package) as z:
            z.extractall(part)
    for f in [part, *part.rglob("*")]:
        os.utime(f, (1700000000, 1700000000))   # some programs store the time: the same for everyone
    part.rename(to)
    return to


def corpus_files():
    for name in SILESIA:
        yield "silesia", "silesia", CORPUS / "silesia" / name
    for d in sorted((CORPUS / "everyday").iterdir()):
        for f in sorted(d.iterdir()):
            yield "everyday", d.name, f


def load():
    return json.loads(RESULTS.read_text()) if RESULTS.exists() else {"files": {}, "sizes": {}, "speed": {}}


def store(r):
    tmp = RESULTS.with_suffix(".tmp")
    tmp.write_text(json.dumps(r, indent=1, sort_keys=True))
    tmp.replace(RESULTS)


def run(command, **names):
    """Runs a shell command; returns (seconds, peak memory in MiB) of it alone."""
    t = time.perf_counter()
    p = subprocess.Popen("exec " + command.format(**{k: f"'{v}'" for k, v in names.items()}), shell=True)
    _, status, usage = os.wait4(p.pid, 0)
    p.returncode = status               # already waited for
    if status:
        raise RuntimeError(f"failed: {command}")
    return time.perf_counter() - t, usage.ru_maxrss / 1024


def round_trip(program, path, repeat=1):
    c, d, _ = PROGRAMS[program]
    best = [1e9, 0, 1e9, 0]
    with tempfile.TemporaryDirectory() as t:
        z, o = os.path.join(t, "z" + EXT.get(program, "")), os.path.join(t, "o")
        for _ in range(repeat):
            for f in (z, o):
                if os.path.exists(f):
                    os.unlink(f)
            a, am = run(c, i=path, z=z)
            b, bm = run(d, i=path, z=z, o=o)
            best = [min(best[0], a), max(best[1], am), min(best[2], b), max(best[3], bm)]
        if not filecmp.cmp(path, o, shallow=False):
            raise RuntimeError(f"{program} did not restore {path}")
        return os.path.getsize(z), best


def sizes(args):
    r = load()
    jobs = []
    for _, _, f in corpus_files():
        key = str(f.relative_to(CORPUS))
        r["files"][key] = f.stat().st_size
        for p in PROGRAMS:
            if key.startswith("everyday") and p in ("scheat -0", "scheat -2", "scheat -4", "scheat -6", "scheat -8"):
                continue                    # not used in the report
            if key not in r["sizes"].get(p, {}) and (not args.only or p in args.only.split(",")):
                jobs.append((p, key))
    jobs.sort(key=lambda j: -r["files"][j[1]])
    print(len(jobs), "measurements")
    last = time.time()
    with cf.ThreadPoolExecutor(args.jobs) as ex:
        futures = {ex.submit(round_trip, p, CORPUS / k): (p, k) for p, k in jobs}
        for f in cf.as_completed(futures):
            p, k = futures[f]
            try:
                r["sizes"].setdefault(p, {})[k] = f.result()[0]
            except Exception as e:
                print(f"FAILED {p} on {k}: {e}", flush=True)
            if time.time() - last > 20:
                store(r)
                last = time.time()
    store(r)


def speed(args):
    r = load()
    r["system"] = {"cpu": next((l.split(":")[1].strip() for l in open("/proc/cpuinfo") if l.startswith("model name")), platform.processor()), "os": platform.platform()}
    r["memory_floor"] = run("true")[1]  # the system counts at least the memory of this script
    r["versions"] = {}
    for p, (_, _, v) in PROGRAMS.items():
        out = subprocess.run(v, shell=True, capture_output=True, text=True)
        r["versions"][p] = next((l.strip() for l in (out.stdout + out.stderr).splitlines() if re.search(r"\d+\.\d+", l)), "?")[:90]
    for p in PROGRAMS:
        old = r["speed"].get(p)
        if (old and not args.again) or (args.only and p not in args.only.split(",")):
            continue
        total = [0, 0, 0, 0, 0]
        for name in args.set.split(","):
            f = CORPUS / name
            size, (c, cm, d, dm) = round_trip(p, f, args.repeat)
            if size != r["sizes"].get(p, {}).get(name, size):
                print(f"{p}: {name} has {size} bytes, not the same as in the size test")
            total = [total[0] + f.stat().st_size, total[1] + c, max(total[2], cm), total[3] + d, max(total[4], dm)]
        n, c, cm, d, dm = total
        new = {"set": args.set, "bytes": n, "compress": n / c / 1e6, "decompress": n / d / 1e6, "compress_mem": cm, "decompress_mem": dm}
        r["speed"][p] = {k: max(v, old[k]) if k not in ("set", "bytes") else v for k, v in new.items()} if old and old["set"] == args.set else new
        print(f"{p:16} {n / c / 1e6:8.2f} MB/s {n / d / 1e6:8.2f} MB/s {cm:7.0f} {dm:7.0f} MiB", flush=True)
        store(r)



def apps(args):
    r = load()
    for name in APPS:
        folder = unpack_app(name)
        files = {str(f.relative_to(folder)): f for f in folder.rglob("*") if f.is_file()}
        size = sum(f.stat().st_size for f in files.values())
        for p, (c, d) in APP_PROGRAMS.items():
            done = r.setdefault("apps", {}).setdefault(name, {"bytes": size, "files": len(files), "results": {}})["results"]
            old = done.get(p)
            if (old and not args.again) or (args.only and p not in args.only.split(",")):
                continue
            os.chdir(folder.parent)
            with tempfile.TemporaryDirectory() as t:
                z, o = Path(t) / "z", Path(t) / "o"
                o.mkdir()
                result = []
                for x in (c, d):
                    start = time.perf_counter()
                    child = subprocess.Popen(x.format(i=folder.name, z=z, o=o), shell=True)
                    _, status, usage = os.wait4(child.pid, 0)
                    child.returncode = status
                    if status:
                        raise RuntimeError(f"failed: {p} on {name}")
                    result += [time.perf_counter() - start, usage.ru_maxrss / 1024]
                back = {str(f.relative_to(o / folder.name)): f for f in o.rglob("*") if f.is_file()}
                if back.keys() != files.keys() or not all(filecmp.cmp(files[k], back[k], shallow=False) for k in files):
                    raise RuntimeError(f"{p} did not restore {name}")
                packed = next(f for f in Path(t).iterdir() if f.is_file()).stat().st_size
            new = {"size": packed, "compress": result[0], "compress_mem": result[1], "decompress": result[2], "decompress_mem": result[3]}
            done[p] = {k: v if k == "size" else max(v, old[k]) if k.endswith("mem") else min(v, old[k]) for k, v in new.items()} if old else new
            print(f"{name:30} {p:20} {packed:12,} {result[0]:6.0f} s {result[2]:6.0f} s {result[1]:6.0f} {result[3]:6.0f} MiB", flush=True)
            store(r)


def report(_):
    import report as rep
    rep.write(load(), PROGRAMS, HERE.parent / "docs" / "BENCHMARKS.md")


if __name__ == "__main__":
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    a.add_argument("action", choices=("fetch", "sizes", "speed", "apps", "report"))
    a.add_argument("-j", "--jobs", type=int, default=os.cpu_count())
    a.add_argument("--only", help="comma separated program names")
    a.add_argument("--set", default="silesia/dickens,silesia/ooffice,silesia/osdb,silesia/xml", help="files for the speed test")
    a.add_argument("--repeat", type=int, default=1)
    a.add_argument("--again", action="store_true", help="speed and apps: measure once more, keep the better times")
    x = a.parse_args()
    sys.exit({"fetch": fetch, "sizes": sizes, "speed": speed, "apps": apps, "report": report}[x.action](x))
