#!/usr/bin/env python3
"""Keeps the version number the same everywhere.

  tools/version.py                 show the version found in every file
  tools/version.py --check 1.2.3   fail unless every file has this version
  tools/version.py --set 1.2.3     write it to every file
  tools/version.py --notes 1.2.3   print the section of CHANGELOG.md
"""
import re, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
V = r"(\d+\.\d+\.\d+)"
PLACES = [("c/include/scheat.h", rf'SCHEAT_VERSION_STRING "{V}"'), ("c/CMakeLists.txt", rf"project\(scheat VERSION {V}"),
          ("rust/Cargo.toml", rf'(?m)^version = "{V}"'), ("rust/Cargo.lock", rf'name = "scheat"\nversion = "{V}"'), ("go/scheat.go", rf'Version = "{V}"'), ("csharp/src/Scheat/Scheat.csproj", rf"<Version>{V}</Version>")]

def found():
    for name, pattern in PLACES:
        m = re.search(pattern, (ROOT / name).read_text())
        yield name, pattern, m[1] if m else None

def main():
    op, arg = (sys.argv[1:] + [None, None])[:2]
    if op == "--notes":
        m = re.search(rf"(?ms)^## \[{re.escape(arg)}\].*?\n(.*?)(?=^## \[|^\[Unreleased\]:|\Z)", (ROOT / "CHANGELOG.md").read_text())
        print(m[1].strip() if m else f"Scheat {arg}")
        return 0
    if op == "--set":
        for name, pattern, old in found():
            text = (ROOT / name).read_text()
            (ROOT / name).write_text(re.sub(pattern, lambda m: m[0].replace(old, arg), text, count=1))
        h = ROOT / "c/include/scheat.h"
        text = h.read_text()
        for part, n in zip(("MAJOR", "MINOR", "PATCH"), arg.split(".")):
            text = re.sub(rf"(SCHEAT_VERSION_{part}) \d+", rf"\1 {n}", text)
        h.write_text(text)
    bad = 0
    for name, _, v in found():
        ok = v is not None and (op is None or v == arg)
        bad += not ok
        print(f"{'ok ' if ok else 'BAD'} {name}: {v}")
    return 1 if bad else 0

sys.exit(main())
