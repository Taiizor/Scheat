//! Damaged archives must be refused: never a panic, a hang or wrong data.

mod common;
use common::*;
use scheat::{DecompressOptions, Error, Options};

#[test]
fn damaged_archives() {
    let Some(dir) = testdata() else { return };
    let mut rng = Rng(88172645463325252);
    for name in [
        "office.zip",
        "document.pdf",
        "mixed.bin",
        "photo_prog.jpg",
        "chart.gif",
        "stereo24.wav",
        "program.exe",
        "mail.eml",
        "machine.bin",
        "opcodes.bin",
        "arm64.bin",
        "copies.gz",
    ] {
        let sample = load(&dir.join("samples").join(name));
        let limits = DecompressOptions::new().threads(2).max_output(sample.len() as u64 * 4 + 1000);
        for level in [1, 4, 7] {
            let good = scheat::compress(&sample, &Options::new().level(level)).unwrap();
            // the last one expands a lot and is slow
            for round in 0..if name == "copies.gz" { 5 } else { 25 } {
                let mut bad = good.clone();
                if round % 5 == 0 {
                    bad.truncate(rng.below(good.len()));
                } else {
                    for _ in 0..=round % 3 {
                        let near = if round % 2 == 1 { good.len().min(300) } else { good.len() };
                        bad[rng.below(near)] ^= 1 << rng.below(8);
                    }
                }
                match scheat::decompress_with(&bad, &limits) {
                    Ok(out) => assert!(out == sample, "{name} level {level} round {round}: wrong data"),
                    Err(_) => assert!(bad != good, "good data refused"),
                }
            }
        }
    }
}

/// Blocks of sorted text, whose decoder walks through a permutation that the data describes.
#[test]
fn damaged_sorted_text() {
    let Some(dir) = testdata() else { return };
    let text = load(&dir.join("samples/english.txt"));
    let mut r = Rng(88172645463325252);
    for (name, size) in [("sorted", text.len()), ("sorted_small", 20001)] {
        let good = load(&dir.join("extra").join(name).with_extension("scheat"));
        for round in 0..300 {
            let mut bad = good.clone();
            bad[20 + r.below(good.len() - 20)] ^= 1 << r.below(8);
            if let Ok(out) = scheat::decompress_with(&bad, &DecompressOptions::new().threads(1 + round % 4)) {
                assert!(out == text[..size], "{name}: damaged data gave a wrong result");
            }
        }
    }
}

/// The side information of layer 5 is short: hit it, not the data.
#[test]
fn damaged_copies() {
    let Some(dir) = testdata() else { return };
    let mut bad = load(&dir.join("extra/copies.scheat"));
    let good = scheat::decompress(&bad).unwrap();
    let mut rng = Rng(7);
    for _ in 0..300 {
        let (at, bit) = (rng.below(900), 1 << rng.below(8));
        bad[at] ^= bit;
        if let Ok(out) = scheat::decompress(&bad) {
            assert!(out == good, "wrong data");
        }
        bad[at] ^= bit;
    }
}

/// Random bodies behind a valid header get past the first checks.
#[test]
fn garbage() {
    let mut rng = Rng(42);
    let limits = DecompressOptions::new().threads(1).max_output(1 << 20);
    for round in 0..4000 {
        let body: Vec<u8> = (0..400).map(|_| if rng.below(3) == 0 { rng.below(8) as u8 } else { rng.next() as u8 }).collect();
        let content = if round % 2 == 0 { rng.below(1 << 20) } else { rng.below(3000) };
        let data = frame(rng.below(10) as u8, rng.below(16) as u8, content as u64, 200, &body);
        assert!(scheat::frame_info(&data).is_ok());
        assert!(scheat::decompress_with(&data, &limits).is_err());
    }
}

/// One group of every kind, whose streams are nothing but noise.
#[test]
fn noise_instead_of_streams() {
    let mut rng = Rng(7);
    let limits = DecompressOptions::new().threads(1);
    for codec in 0..4u8 {
        for par in [0u32, 1, 2, 300, 1 << 14 | 90, 2 << 14 | 90, 3 << 14 | 90] {
            for kind in 0..4u8 {
                if (kind > 0 && codec > 0) || (kind == 3 && par < 1 << 14) || (kind == 0 && codec == 0 && par > 0) {
                    continue;
                }
                let par = if kind == 1 || kind == 2 { par & 1 << 13 } else { par };
                // no layers, one segment, codec with 10 table bits, no warm-up, one group
                let mut body = vec![0];
                let varint = |body: &mut Vec<u8>, mut v: u32| {
                    while v >= 128 {
                        body.push(v as u8 | 128);
                        v >>= 7;
                    }
                    body.push(v as u8);
                };
                varint(&mut body, 32768);
                varint(&mut body, kind as u32);
                varint(&mut body, par);
                if kind == 0 {
                    body.extend([codec << 5 | 10, 0]);
                }
                body.push(1);
                varint(&mut body, 5000);
                body.extend((0..5000 + 8).map(|_| rng.next() as u8));
                let data = frame(7, 0, 32768, 200, &body);
                let result = scheat::decompress_with(&data, &limits);
                assert!(matches!(result, Err(Error::Corrupt | Error::Checksum)), "codec {codec} kind {kind} par {par:x}");
            }
        }
    }
}

/// Small files that claim to be huge must not take the memory they ask for.
#[test]
fn absurd_sizes() {
    let body = [0u8; 20];
    for (content, memory) in [(1 << 30, 65536), (1 << 30, 0), ((1 << 30) + 1, 0), (5, 65537), (5, 1 << 44)] {
        assert!(matches!(scheat::decompress(&frame(7, 0, content, memory, &body)), Err(Error::Corrupt)));
    }
    let limits = DecompressOptions::new().max_memory(1 << 20);
    assert!(matches!(scheat::decompress_with(&frame(7, 0, 5, 65536, &body), &limits), Err(Error::Limit)));
    // thousands of frames of 1 GiB each: at most out of memory, not a crash
    let many = frame(7, 0, 1 << 30, 65536, &body).repeat(100_000);
    assert!(scheat::decompress(&many).is_err());
}
