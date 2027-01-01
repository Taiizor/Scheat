//! The public interface: options, limits, streams, threads, round trips.

mod common;
use common::*;
use scheat::{DecompressOptions, Error, Options};
use std::io::{self, Read};

const TEXT: &[u8] = b"The quick brown fox jumps over the lazy dog. The quick brown fox jumps over the lazy dog again.";

/// Text, records, noise, sound and zeros without any test data.
fn synthetic(n: usize) -> Vec<u8> {
    let mut rng = Rng(3);
    let part = |i: usize, rng: &mut Rng| match i / 70_000 % 5 {
        0 => b"it was the best of times, it was the worst of times\n"[(i + i / 977) % 52],
        1 => {
            if i % 24 < 17 {
                (i % 24 * 9 + i / 5000) as u8
            } else {
                rng.next() as u8
            }
        }
        2 => rng.next() as u8,
        3 => ((((i / 2) as f64 * 0.03).sin() * 9000.0) as i16 + (rng.next() % 64) as i16).to_le_bytes()[i % 2],
        _ => 0,
    };
    (0..n).map(|i| part(i, &mut rng)).collect()
}

#[test]
fn basics() {
    let c = scheat::compress(TEXT, &Options::default()).unwrap();
    assert!(c.len() < TEXT.len());
    assert_eq!(scheat::decompress(&c).unwrap(), TEXT);
    let info = scheat::frame_info(&c).unwrap();
    assert_eq!((info.content_size, info.frame_size, info.level, info.archive), (TEXT.len() as u64, c.len() as u64, 5, false));
    for k in 0..6 {
        assert!(matches!(scheat::frame_info(&c[..k]), Err(Error::Truncated)), "info with {k} bytes");
    }
    assert!(matches!(scheat::frame_info(b"PK\x03\x04abcdefgh"), Err(Error::Format)));
    assert!(matches!(scheat::decompress(TEXT), Err(Error::Format)));
    assert!(matches!(scheat::decompress(b""), Err(Error::Truncated)));
    assert!(matches!(scheat::compress(TEXT, &Options::new().level(10)), Err(Error::InvalidArgument)));
    assert!(matches!(scheat::compress(TEXT, &Options::new().frame_size(scheat::FRAME_MAX + 1)), Err(Error::InvalidArgument)));
    // an unknown format version or feature flag must be refused clearly
    let mut v = c.clone();
    v[4] += 0x10;
    assert!(matches!(scheat::frame_info(&v), Err(Error::Version)));
    assert!(matches!(scheat::frame_info(&frame(5, 32, 0, 0, &[])), Err(Error::Version)));
    assert!(scheat::frame_info(&frame(5, 1, 0, 0, &[])).unwrap().archive);
    // concatenated frames decode to concatenated content
    let two = [&c[..], &scheat::compress(b"", &Options::default()).unwrap(), &c].concat();
    assert_eq!(scheat::decompress(&two).unwrap(), [TEXT, TEXT].concat());
    assert_eq!(scheat::default_frame_size(9), 512 << 20);
}

#[test]
fn error_is_a_proper_error() {
    let e: Box<dyn std::error::Error + Send + Sync> = Error::Corrupt.into();
    assert_eq!(e.to_string(), "data is damaged");
    let e = Error::from(io::Error::other("disk on fire"));
    assert_eq!(e.to_string(), "disk on fire");
    assert!(std::error::Error::source(&e).is_some());
}

/// Sizes around the segment and header boundaries, several kinds of content.
#[test]
fn roundtrip_sizes() {
    let mut rng = Rng(88172645463325252);
    for kind in 0..5 {
        for n in [0, 1, 2, 3, 7, 15, 16, 17, 100, 4095, 32767, 32768, 32769, 65535, 65537, 98305, 131071, 300_001] {
            let byte = |i: usize| match kind {
                0 => rng.next() as u8,
                1 => 0,
                2 => b"abcabd  \n"[rng.below(9)],
                3 => (if i % 2 == 1 { 1 } else { i >> 3 }) as u8 ^ rng.below(3) as u8,
                _ => (i % 251) as u8,
            };
            let data: Vec<u8> = (0..n).map(byte).collect();
            for level in [1, 3, 5, 7] {
                let c = scheat::compress(&data, &Options::new().level(level)).unwrap();
                assert!(c.len() <= n + 40, "level {level}: {n} -> {}", c.len());
                assert!(scheat::decompress(&c).unwrap() == data, "kind {kind}, {n} bytes, level {level}");
            }
        }
    }
}

#[test]
fn limits() {
    let data = synthetic(200_000);
    let c = scheat::compress(&data, &Options::new().level(7)).unwrap();
    let n = data.len() as u64;
    assert!(matches!(scheat::decompress_with(&c, &DecompressOptions::new().max_output(n - 1)), Err(Error::Limit)));
    let options = DecompressOptions::new().max_output(n);
    assert!(matches!(scheat::decompress_with(&c, &options.clone().max_memory(1 << 20)), Err(Error::Limit)));
    let needed = scheat::frame_info(&c).unwrap().memory;
    assert!(matches!(scheat::decompress_with(&c, &options.clone().max_memory(needed - 1)), Err(Error::Limit)));
    assert!(scheat::decompress_with(&c, &options.clone().threads(8).max_memory(needed)).unwrap() == data);
    // the output limit counts all frames together
    let two = c.repeat(2);
    assert!(matches!(scheat::decompress_with(&two, &options), Err(Error::Limit)));
    let mut sink = Vec::new();
    assert!(matches!(scheat::decompress_stream(&two[..], &mut sink, &options), Err(Error::Limit)));
    assert!(sink == data, "the first frame is fine");
}

#[test]
fn threads_do_not_change_the_result() {
    // changed repetitions, so that there are several groups of every kind
    let part = synthetic(350_000);
    let data: Vec<u8> = (0..part.len() * 8).map(|i| part[i % part.len()] ^ if i % 1021 == 0 { (i >> 9) as u8 } else { 0 }).collect();
    for (level, threads) in [(3, &[3, 8][..]), (5, &[2]), (7, &[4])] {
        let options = Options::new().level(level);
        let c = scheat::compress(&data, &options.clone().threads(1)).unwrap();
        for &t in threads {
            assert!(scheat::compress(&data, &options.clone().threads(t)).unwrap() == c, "level {level}, {t} threads");
            assert!(scheat::decompress_with(&c, &DecompressOptions::new().threads(t)).unwrap() == data, "level {level}, {t} threads");
        }
    }
    let c = scheat::compress(&data, &Options::new().level(3)).unwrap();
    assert!(scheat::decompress_with(&c, &DecompressOptions::new().threads(1)).unwrap() == data);
}

/// Returns its data in small, uneven portions.
struct Trickle<'a>(&'a [u8], Rng);
impl Read for Trickle<'_> {
    fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
        let n = (1 + self.1.below(5000)).min(buf.len());
        self.0.read(&mut buf[..n])
    }
}

#[test]
fn streams() {
    for n in [0, 1, 65535, 65536, 65537, 131_072, 400_000] {
        let data = synthetic(n);
        for level in [0, 1, 6] {
            let options = Options::new().level(level).frame_size(65536);
            let whole = scheat::compress(&data, &options).unwrap();
            let mut c = Vec::new();
            assert_eq!(scheat::compress_stream(Trickle(&data, Rng(1)), &mut c, &options).unwrap(), whole.len() as u64);
            assert!(c == whole, "{n} bytes, level {level}");
            let mut d = Vec::new();
            assert_eq!(scheat::decompress_stream(Trickle(&c, Rng(2)), &mut d, &DecompressOptions::default()).unwrap(), n as u64);
            assert!(d == data && scheat::decompress(&c).unwrap() == data);
            for cut in [1, 9, c.len() / 2] {
                let cut = &c[..c.len() - cut.min(c.len())];
                assert!(scheat::decompress_stream(cut, &mut Vec::new(), &DecompressOptions::default()).is_err() || n > 65536);
                assert!(scheat::decompress(cut).is_err() || n > 65536);
            }
        }
    }
    let mut none = Vec::new();
    assert!(matches!(scheat::decompress_stream(&b""[..], &mut none, &DecompressOptions::default()), Err(Error::Truncated)));
}

#[test]
fn io_errors_are_reported() {
    struct Broken;
    impl Read for Broken {
        fn read(&mut self, _: &mut [u8]) -> io::Result<usize> {
            Err(io::Error::other("broken"))
        }
    }
    impl io::Write for Broken {
        fn write(&mut self, _: &[u8]) -> io::Result<usize> {
            Err(io::Error::other("broken"))
        }
        fn flush(&mut self) -> io::Result<()> {
            Ok(())
        }
    }
    let c = scheat::compress(TEXT, &Options::default()).unwrap();
    assert!(matches!(scheat::compress_stream(Broken, Vec::new(), &Options::default()), Err(Error::Io(_))));
    assert!(matches!(scheat::compress_stream(TEXT, Broken, &Options::default()), Err(Error::Io(_))));
    assert!(matches!(scheat::decompress_stream(Broken, Vec::new(), &DecompressOptions::default()), Err(Error::Io(_))));
    assert!(matches!(scheat::decompress_stream(&c[..], Broken, &DecompressOptions::default()), Err(Error::Io(_))));
}
