//! Scheat: lossless compression that looks inside your files.
//!
//! Most files you want to make smaller are already compressed inside: PDF, Office
//! documents, PNG, JPEG, ZIP, GIF. Scheat takes such streams apart, compresses their
//! content with far better models, and rebuilds every byte when decompressing. Text,
//! tables, records, pictures and sound get models of their own.
//!
//! This crate is a native Rust implementation without dependencies and without
//! `unsafe`. It produces exactly the same bytes as the C library.
//!
//! ```
//! let data = "so much depends upon a red wheel barrow ".repeat(50);
//! let packed = scheat::compress(data.as_bytes(), &scheat::Options::default())?;
//! assert!(packed.len() < data.len() / 10);
//! assert_eq!(scheat::decompress(&packed)?, data.as_bytes());
//! # Ok::<(), scheat::Error>(())
//! ```
//!
//! Levels 1 to 5 use a dictionary coder and decompress quickly. Levels 6 to 9 use
//! context mixing: much smaller results, but compressing and decompressing take
//! equally long (around half a megabyte per second and thread at level 7). Level 6 is
//! an exception for prose and databases, which it handles about ten times as fast.
//!
//! Data is stored in independent *frames* of up to 1 GiB. [`compress`] and
//! [`decompress`] work in memory; [`compress_stream`] and [`decompress_stream`]
//! handle one frame at a time.
//!
//! Decoding is safe for untrusted input: damaged data leads to an [`Error`]. A small
//! file can still legitimately expand to gigabytes; set limits with
//! [`DecompressOptions`] where that matters.
#![forbid(unsafe_code)]
// The code follows the C reference file by file. These lints would pull it apart.
#![allow(clippy::needless_range_loop, clippy::precedence, clippy::collapsible_if)]

mod analyse;
mod arm64;
mod bits;
mod bwt;
mod code;
mod common;
mod deflate;
mod filters;
mod frame;
mod gif;
mod jpeg;
mod lz;
mod media;
mod mix;
mod recompress;
mod rls;
mod sampled;
mod split;
mod thread;

use std::fmt;
use std::io::{self, Read, Write};

/// Compiles the example in the README.
#[cfg(doctest)]
#[doc = include_str!("../README.md")]
struct Readme;

/// Largest number of input bytes in one frame.
pub const FRAME_MAX: usize = frame::FRAME_MAX;

/// This many bytes always suffice for [`frame_info`].
pub const HEADER_MAX: usize = frame::HEADER_MAX;

/// What went wrong.
#[derive(Debug)]
#[non_exhaustive]
pub enum Error {
    /// An option is outside its valid range.
    InvalidArgument,
    /// The system refused a large allocation.
    OutOfMemory,
    /// The data is not in Scheat format.
    Format,
    /// Written by a newer, incompatible version.
    Version,
    /// The data is damaged.
    Corrupt,
    /// Decoded, but the checksum does not match: the data is damaged.
    Checksum,
    /// The data ends inside a frame.
    Truncated,
    /// A limit in [`DecompressOptions`] was exceeded.
    Limit,
    /// Reading or writing failed (only with streams).
    Io(io::Error),
}
impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(match self {
            Error::InvalidArgument => "invalid argument",
            Error::OutOfMemory => "out of memory",
            Error::Format => "not in Scheat format",
            Error::Version => "written by a newer version of Scheat",
            Error::Corrupt => "data is damaged",
            Error::Checksum => "checksum mismatch: data is damaged",
            Error::Truncated => "unexpected end of data",
            Error::Limit => "a configured limit was exceeded",
            Error::Io(e) => return e.fmt(f),
        })
    }
}
impl std::error::Error for Error {
    fn source(&self) -> Option<&(dyn std::error::Error + 'static)> {
        match self {
            Error::Io(e) => Some(e),
            _ => None,
        }
    }
}
impl From<io::Error> for Error {
    fn from(e: io::Error) -> Error {
        Error::Io(e)
    }
}
impl From<common::Fail> for Error {
    fn from(e: common::Fail) -> Error {
        match e {
            common::Fail::Corrupt => Error::Corrupt,
            common::Fail::Memory => Error::OutOfMemory,
        }
    }
}

/// Compression settings.
///
/// ```
/// let options = scheat::Options::new().level(7).threads(2);
/// assert_eq!(options.level, 7);
/// ```
#[derive(Clone, Debug, PartialEq, Eq)]
#[non_exhaustive]
pub struct Options {
    /// 0 (store) to 9 (smallest); the default is 5.
    pub level: u8,
    /// Number of threads, 0 (the default): one per CPU. Never changes the output.
    pub threads: usize,
    /// Look inside PDF, ZIP, PNG, JPEG and other compressed data (on by default).
    pub recompress: bool,
    /// Input bytes per frame, 64 KiB to 1 GiB. `None` (the default): chosen from the
    /// level, see [`default_frame_size`].
    pub frame_size: Option<usize>,
}
impl Default for Options {
    fn default() -> Options {
        Options { level: 5, threads: 0, recompress: true, frame_size: None }
    }
}
impl Options {
    /// The default settings: level 5, one thread per CPU.
    pub fn new() -> Options {
        Options::default()
    }
    /// Sets the level, 0 (store) to 9 (smallest).
    #[must_use]
    pub fn level(mut self, level: u8) -> Options {
        self.level = level;
        self
    }
    /// Sets the number of threads. 0: one per CPU.
    #[must_use]
    pub fn threads(mut self, threads: usize) -> Options {
        self.threads = threads;
        self
    }
    /// Whether to look inside PDF, ZIP, PNG, JPEG and other compressed data.
    #[must_use]
    pub fn recompress(mut self, recompress: bool) -> Options {
        self.recompress = recompress;
        self
    }
    /// Sets the number of input bytes per frame, at most [`FRAME_MAX`]. Less than
    /// 64 KiB counts as 64 KiB. Smaller frames need less memory and compress worse.
    #[must_use]
    pub fn frame_size(mut self, bytes: usize) -> Options {
        self.frame_size = Some(bytes);
        self
    }
}

/// Settings and limits for decompression.
///
/// ```
/// let options = scheat::DecompressOptions::new().max_output(100 << 20).max_memory(1 << 30);
/// let packed = scheat::compress(b"small", &scheat::Options::default())?;
/// assert_eq!(scheat::decompress_with(&packed, &options)?, b"small");
/// # Ok::<(), scheat::Error>(())
/// ```
#[derive(Clone, Debug, Default, PartialEq, Eq)]
#[non_exhaustive]
pub struct DecompressOptions {
    /// Number of threads, 0 (the default): one per CPU.
    pub threads: usize,
    /// Refuse to produce more bytes than this ([`Error::Limit`]).
    pub max_output: Option<u64>,
    /// Refuse frames that need more memory than this ([`Error::Limit`]). It also limits
    /// the number of threads, because every one needs a model of its own.
    pub max_memory: Option<u64>,
}
impl DecompressOptions {
    /// One thread per CPU, no limits.
    pub fn new() -> DecompressOptions {
        DecompressOptions::default()
    }
    /// Sets the number of threads. 0: one per CPU.
    #[must_use]
    pub fn threads(mut self, threads: usize) -> DecompressOptions {
        self.threads = threads;
        self
    }
    /// Refuses to produce more than this many bytes.
    #[must_use]
    pub fn max_output(mut self, bytes: u64) -> DecompressOptions {
        self.max_output = Some(bytes);
        self
    }
    /// Refuses frames that need more memory than this.
    #[must_use]
    pub fn max_memory(mut self, bytes: u64) -> DecompressOptions {
        self.max_memory = Some(bytes);
        self
    }
}

/// What the header of a frame says.
#[derive(Clone, Debug, PartialEq, Eq)]
#[non_exhaustive]
pub struct FrameInfo {
    /// Size of the original data.
    pub content_size: u64,
    /// Size of the frame, header included.
    pub frame_size: u64,
    /// Memory in bytes needed to decode with one thread, roughly.
    pub memory: u64,
    /// Level it was written with.
    pub level: u8,
    /// The content is a tar stream made from files or directories by the command line tool.
    pub archive: bool,
}

/// Input bytes per frame if [`Options::frame_size`] is not set: 64 to 512 MiB.
pub fn default_frame_size(level: u8) -> usize {
    frame::default_frame_size(level)
}

/// Compresses `data`.
///
/// ```
/// let packed = scheat::compress(&[7; 100_000], &scheat::Options::new().level(3))?;
/// assert!(packed.len() < 200);
/// # Ok::<(), scheat::Error>(())
/// ```
///
/// # Errors
/// [`Error::InvalidArgument`] for a level above 9 or a frame size above [`FRAME_MAX`],
/// [`Error::OutOfMemory`] if the model does not fit into memory.
pub fn compress(data: &[u8], options: &Options) -> Result<Vec<u8>, Error> {
    frame::compress(data, options)
}

/// Decompresses one or more concatenated frames.
///
/// There is no limit on the size of the result; use [`decompress_with`] for data from
/// untrusted sources.
///
/// ```
/// let mut packed = scheat::compress(b"one, ", &scheat::Options::default())?;
/// packed.extend(scheat::compress(b"two", &scheat::Options::default())?);
/// assert_eq!(scheat::decompress(&packed)?, b"one, two");
/// assert!(matches!(scheat::decompress(b"something else"), Err(scheat::Error::Format)));
/// # Ok::<(), scheat::Error>(())
/// ```
///
/// # Errors
/// If the data is damaged, incomplete, or not in Scheat format.
pub fn decompress(data: &[u8]) -> Result<Vec<u8>, Error> {
    frame::decompress(data, &DecompressOptions::default())
}

/// Decompresses one or more concatenated frames within limits.
///
/// ```
/// use scheat::{DecompressOptions, Error, Options};
/// let packed = scheat::compress(&[0; 1 << 20], &Options::default())?;
/// let strict = DecompressOptions::new().max_output(1000);
/// assert!(matches!(scheat::decompress_with(&packed, &strict), Err(Error::Limit)));
/// # Ok::<(), Error>(())
/// ```
///
/// # Errors
/// Like [`decompress`], and [`Error::Limit`] if a limit is exceeded.
pub fn decompress_with(data: &[u8], options: &DecompressOptions) -> Result<Vec<u8>, Error> {
    frame::decompress(data, options)
}

/// Reads the header of the frame at the start of `data`.
///
/// ```
/// let packed = scheat::compress(&[1; 5000], &scheat::Options::new().level(2))?;
/// let info = scheat::frame_info(&packed)?;
/// assert_eq!((info.content_size, info.level), (5000, 2));
/// assert_eq!(info.frame_size, packed.len() as u64);
/// # Ok::<(), scheat::Error>(())
/// ```
///
/// # Errors
/// [`Error::Truncated`]: supply more bytes ([`HEADER_MAX`] always suffice). Otherwise
/// like [`decompress`].
pub fn frame_info(data: &[u8]) -> Result<FrameInfo, Error> {
    frame::frame_info(data)
}

/// Compresses everything from `input`, frame by frame, and returns the number of bytes
/// written to `output`. The result is the same as with [`compress`].
///
/// ```
/// let input = vec![42; 300_000];
/// let options = scheat::Options::new().level(1).frame_size(1 << 17);
/// let (mut packed, mut output) = (Vec::new(), Vec::new());
/// scheat::compress_stream(&input[..], &mut packed, &options)?;
/// scheat::decompress_stream(&packed[..], &mut output, &Default::default())?;
/// assert_eq!(output, input);
/// # Ok::<(), scheat::Error>(())
/// ```
///
/// # Errors
/// Like [`compress`], and [`Error::Io`] if reading or writing fails.
pub fn compress_stream(input: impl Read, output: impl Write, options: &Options) -> Result<u64, Error> {
    frame::compress_stream(input, output, options)
}

/// Decompresses everything from `input`, frame by frame, and returns the number of bytes
/// written to `output`. A frame is only written after its checksum was verified.
///
/// # Errors
/// Like [`decompress_with`], and [`Error::Io`] if reading or writing fails. Frames before
/// the damaged one have been written by then.
pub fn decompress_stream(input: impl Read, output: impl Write, options: &DecompressOptions) -> Result<u64, Error> {
    frame::decompress_stream(input, output, options)
}
