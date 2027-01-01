//! Helpers shared by the integration tests.
#![allow(dead_code)]

use std::path::{Path, PathBuf};

/// `../testdata` of the repository, or `None` (with a message) in the published crate.
pub fn testdata() -> Option<PathBuf> {
    let dir = Path::new(env!("CARGO_MANIFEST_DIR")).join("../testdata");
    if dir.join("vectors/manifest.txt").is_file() {
        return Some(dir);
    }
    eprintln!("SKIPPED: {} is missing. The samples are only part of the repository, not of the published crate.", dir.display());
    None
}

pub fn load(path: &Path) -> Vec<u8> {
    std::fs::read(path).unwrap_or_else(|e| panic!("{}: {e}", path.display()))
}

/// A sample of the manifest. "generated" is enough text to be sorted, in two sections.
pub fn sample(dir: &Path, name: &str) -> Vec<u8> {
    if name != "generated" {
        return load(&dir.join("samples").join(name));
    }
    let text = load(&dir.join("samples/english.txt"));
    let (mut out, mut x) = (Vec::new(), 1u32);
    while out.len() < 4300000 {
        x = x.wrapping_mul(1103515245).wrapping_add(12345);
        let at = (x >> 8) as usize % (text.len() - 64);
        out.extend_from_slice(&text[at..at + 4 + (x >> 27) as usize]);
    }
    out.truncate(4300000);
    out
}

/// One line of the manifest.
pub struct Vector {
    pub name: String,
    pub level: u8,
    pub size: usize,
    pub hash: u64,
    pub packed: usize,
    pub packed_hash: u64,
}
pub fn vectors(dir: &Path) -> Vec<Vector> {
    let text = String::from_utf8(load(&dir.join("vectors/manifest.txt"))).unwrap();
    let lines = text.lines().filter(|l| !l.starts_with('#') && !l.is_empty());
    let parse = |l: &str| {
        let f: Vec<&str> = l.split_whitespace().collect();
        let hex = |s| u64::from_str_radix(s, 16).unwrap();
        Vector {
            name: f[0].to_string(),
            level: f[1].parse().unwrap(),
            size: f[2].parse().unwrap(),
            hash: hex(f[3]),
            packed: f[4].parse().unwrap(),
            packed_hash: hex(f[5]),
        }
    };
    lines.map(parse).collect()
}

/// xorshift64
pub struct Rng(pub u64);
impl Rng {
    pub fn next(&mut self) -> u32 {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        (self.0 >> 32) as u32
    }
    pub fn below(&mut self, n: usize) -> usize {
        self.next() as usize % n
    }
}

/// XXH64, written independently of the library.
pub fn xxh64(data: &[u8]) -> u64 {
    const A: u64 = 11400714785074694791;
    const B: u64 = 14029467366897019727;
    const C: u64 = 1609587929392839161;
    const D: u64 = 9650029242287828579;
    const E: u64 = 2870177450012600261;
    let word = |p: &[u8]| p.iter().rev().fold(0u64, |v, &x| v << 8 | x as u64);
    let round = |acc: u64, v: u64| acc.wrapping_add(v.wrapping_mul(B)).rotate_left(31).wrapping_mul(A);
    let mut h = E;
    let long = data.len() / 32 * 32;
    if long > 0 {
        let mut v = [A.wrapping_add(B), B, 0, 0u64.wrapping_sub(A)];
        for (i, p) in data[..long].chunks(8).enumerate() {
            v[i % 4] = round(v[i % 4], word(p));
        }
        h = [1, 7, 12, 18].iter().zip(v).fold(0, |h: u64, (&r, v)| h.wrapping_add(v.rotate_left(r)));
        h = v.iter().fold(h, |h, &v| (h ^ round(0, v)).wrapping_mul(A).wrapping_add(D));
    }
    h = h.wrapping_add(data.len() as u64);
    let mut rest = &data[long..];
    while rest.len() >= 8 {
        h = (h ^ round(0, word(&rest[..8]))).rotate_left(27).wrapping_mul(A).wrapping_add(D);
        rest = &rest[8..];
    }
    if rest.len() >= 4 {
        h = (h ^ word(&rest[..4]).wrapping_mul(A)).rotate_left(23).wrapping_mul(B).wrapping_add(C);
        rest = &rest[4..];
    }
    for &x in rest {
        h = (h ^ (x as u64).wrapping_mul(E)).rotate_left(11).wrapping_mul(A);
    }
    h = (h ^ h >> 33).wrapping_mul(B);
    h = (h ^ h >> 29).wrapping_mul(C);
    h ^ h >> 32
}

/// A frame header with a valid checksum, followed by `body`.
pub fn frame(level: u8, flags: u8, content: u64, memory: u64, body: &[u8]) -> Vec<u8> {
    let mut b = b"SCHT".to_vec();
    b.extend([1 << 4 | level, flags]);
    for mut v in [content, body.len() as u64, memory] {
        while v >= 128 {
            b.push(v as u8 | 128);
            v >>= 7;
        }
        b.push(v as u8);
    }
    let check = xxh64(&b);
    b.extend(&check.to_le_bytes()[..2]);
    b.extend(body);
    b
}
