//! Every implementation must produce exactly the archives listed in
//! `testdata/vectors/manifest.txt`, and read them.

mod common;
use common::*;
use scheat::{DecompressOptions, Error, Options};
use std::time::Instant;

#[test]
fn encoder_matches_manifest() {
    let Some(dir) = testdata() else { return };
    let vectors = vectors(&dir);
    assert!(vectors.len() > 50, "only {} vectors", vectors.len());
    let mut failed = Vec::new();
    for v in &vectors {
        let sample = sample(&dir, &v.name);
        assert!(sample.len() == v.size && xxh64(&sample) == v.hash, "{}: the sample itself changed", v.name);
        let packed = scheat::compress(&sample, &Options::new().level(v.level)).unwrap();
        if packed.len() != v.packed || xxh64(&packed) != v.packed_hash {
            failed.push(format!("{} level {}: {} bytes instead of {}, or different ones", v.name, v.level, packed.len(), v.packed));
        }
        if v.level == 1 || v.level == 6 {
            assert!(scheat::decompress(&packed).unwrap() == sample, "{} level {}", v.name, v.level);
        }
    }
    assert!(failed.is_empty(), "{failed:#?}");
}

#[test]
fn decoder_reads_stored_vectors() {
    let Some(dir) = testdata() else { return };
    let mut count = 0;
    for entry in std::fs::read_dir(dir.join("vectors")).unwrap() {
        let path = entry.unwrap().path();
        let name = path.file_name().unwrap().to_str().unwrap().to_string();
        let Some((sample, level)) = name.strip_suffix(".scheat").and_then(|n| n.rsplit_once('.')) else { continue };
        let packed = load(&path);
        let info = scheat::frame_info(&packed).unwrap();
        assert_eq!((info.level.to_string(), info.frame_size), (level.to_string(), packed.len() as u64), "{name}");
        assert!(scheat::decompress(&packed).unwrap() == load(&dir.join("samples").join(sample)), "{name}");
        count += 1;
    }
    assert!(count >= 50, "only {count} files");
}

#[test]
fn samples_roundtrip_at_level_8_and_without_recompression() {
    let Some(dir) = testdata() else { return };
    for name in ["office.zip", "photo_prog.jpg", "mixed.bin", "program.exe", "stereo16.wav"] {
        let sample = load(&dir.join("samples").join(name));
        for options in [Options::new().level(8), Options::new().level(7).recompress(false), Options::new().level(3).recompress(false)] {
            let packed = scheat::compress(&sample, &options).unwrap();
            assert!(scheat::decompress(&packed).unwrap() == sample, "{name} {options:?}");
        }
    }
}

/// Inputs that once broke something, too expensive or too odd for the manifest.
#[test]
fn regressions() {
    let Some(dir) = testdata() else { return };
    // repeated recompression: the content expands more and more
    let data = load(&dir.join("extra/nested.gz"));
    let packed = scheat::compress(&data, &Options::new().level(2)).unwrap();
    assert!(scheat::decompress(&packed).unwrap() == data);
    // archives of earlier versions
    for (sample, level) in [
        ("program.exe", 3),
        ("program.exe", 7),
        ("mixed.bin", 7),
        ("arm64.elf", 3),
        ("machine.bin", 7),
        ("copies.gz", 7),
        ("mixed.bin", 6),
        ("opcodes.bin", 9),
        ("tables.bin", 7),
        ("photo.bmp", 6),
    ] {
        let old = load(&dir.join(format!("old/{sample}.{level}.scheat")));
        assert!(scheat::decompress(&old).unwrap() == load(&dir.join("samples").join(sample)), "old {sample} {level}");
    }
    // small blocks of sorted text
    let text = load(&dir.join("samples/english.txt"));
    for (name, size) in [("sorted", text.len()), ("sorted_small", 20001)] {
        for threads in [1, 2, 8] {
            let packed = load(&dir.join("extra").join(name).with_extension("scheat"));
            let result = scheat::decompress_with(&packed, &DecompressOptions::new().threads(threads));
            assert!(result.unwrap() == text[..size], "{name}, {threads} threads");
        }
    }
    // a stream that would be rebuilt far beyond the size of the frame, and streams that once took seconds
    for name in ["oversized", "slow_gif", "slow_jpeg"] {
        let data = load(&dir.join("extra").join(name).with_extension("scheat"));
        for t in [1, 4] {
            let start = Instant::now();
            let result = scheat::decompress_with(&data, &DecompressOptions::new().threads(t));
            assert!(matches!(result, Err(Error::Corrupt)), "{name}, {t} threads");
            // a few milliseconds now, 2 to 4 seconds before; generous, because test machines are busy
            assert!(!name.starts_with("slow") || start.elapsed().as_secs_f64() < 1.5, "{name} took {:?}", start.elapsed());
        }
    }
}
