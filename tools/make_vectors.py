#!/usr/bin/env python3
"""Rebuilds testdata/vectors with the reference implementation.

Only needed when the format or the encoder changes on purpose: every
implementation is tested against these files.
usage: tools/make_vectors.py path/to/scheat
"""
import subprocess, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent / "testdata"
LEVELS = (0, 1, 2, 3, 4, 5, 6, 7, 9)
SOME = {"memory.gz": (2, 7), "memory.jpg": (3,), "copies.gz": (5, 7), "generated": (6,)}      # large content: only a few levels, to save time
M = (1 << 64) - 1

def generated():
    """Enough text to be sorted, in two sections; the tests generate it, too."""
    text, out, x = (ROOT / "samples/english.txt").read_bytes(), bytearray(), 1
    while len(out) < 4300000:
        x = (x * 1103515245 + 12345) & 0xffffffff
        at = (x >> 8) % (len(text) - 64)
        out += text[at:at + 4 + (x >> 27)]
    return bytes(out[:4300000])

def xxh64(b):
    A, B, C, D, E = 11400714785074694791, 14029467366897019727, 1609587929392839161, 9650029242287828579, 2870177450012600261
    rot = lambda x, r: (x << r | x >> (64 - r)) & M
    p, n = 0, len(b)
    if n >= 32:
        v = [(A + B) & M, B, 0, -A & M]
        while n - p >= 32:
            for i in range(4):
                v[i] = rot((v[i] + int.from_bytes(b[p + 8 * i:p + 8 * i + 8], "little") * B) & M, 31) * A & M
            p += 32
        h = (rot(v[0], 1) + rot(v[1], 7) + rot(v[2], 12) + rot(v[3], 18)) & M
        for x in v:
            h = ((h ^ rot(x * B & M, 31) * A & M) * A + D) & M
    else:
        h = E
    h = (h + n) & M
    while n - p >= 8:
        h = (rot(h ^ rot(int.from_bytes(b[p:p + 8], "little") * B & M, 31) * A & M, 27) * A + D) & M
        p += 8
    if n - p >= 4:
        h = (rot(h ^ int.from_bytes(b[p:p + 4], "little") * A & M, 23) * B + C) & M
        p += 4
    for x in b[p:]:
        h = rot(h ^ x * E & M, 11) * A & M
    h = (h ^ h >> 33) * B & M
    h = (h ^ h >> 29) * C & M
    return h ^ h >> 32

def main():
    tool = sys.argv[1]
    out = ROOT / "vectors"
    out.mkdir(exist_ok=True)
    for old in out.glob("*.scheat"):
        old.unlink()
    lines = ["# sample level size xxh64 compressed_size compressed_xxh64"]
    for name, data in [(f.name, f.read_bytes()) for f in sorted((ROOT / "samples").iterdir())] + [("generated", generated())]:
        for level in SOME.get(name, LEVELS):
            packed = subprocess.run([tool, "compress", f"-{level}", "-q", "--stdout"], input=data, check=True, capture_output=True).stdout
            lines.append(f"{name} {level} {len(data)} {xxh64(data):016x} {len(packed)} {xxh64(packed):016x}")
            if level in (3, 7):
                (out / f"{name}.{level}.scheat").write_bytes(packed)
    (out / "manifest.txt").write_text("\n".join(lines) + "\n")
    print(len(lines) - 1, "vectors")

main()
