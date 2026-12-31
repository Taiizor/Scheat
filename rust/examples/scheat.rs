//! Compress or decompress a file:
//!
//! ```text
//! cargo run --release --example scheat -- compress [-0 ... -9] [-T threads] INPUT OUTPUT
//! cargo run --release --example scheat -- decompress [-T threads] INPUT OUTPUT
//! ```
//!
//! `-` stands for standard input or output.

use std::fs::File;
use std::io::{self, BufWriter, Read, Write};
use std::process::ExitCode;

const USAGE: &str = "usage: scheat compress [-0 ... -9] [-T threads] INPUT OUTPUT\n       scheat decompress [-T threads] INPUT OUTPUT";

fn run() -> Result<(), Box<dyn std::error::Error>> {
    let mut args = std::env::args().skip(1);
    let command = args.next().ok_or(USAGE)?;
    let (mut level, mut threads, mut files) = (5, 0, Vec::new());
    while let Some(a) = args.next() {
        match a.as_bytes() {
            [b'-', digit @ b'0'..=b'9'] => level = digit - b'0',
            b"-T" => threads = args.next().ok_or(USAGE)?.parse()?,
            _ => files.push(a),
        }
    }
    let [input, output] = &files[..] else { return Err(USAGE.into()) };
    let input: Box<dyn Read> = if input == "-" { Box::new(io::stdin().lock()) } else { Box::new(File::open(input)?) };
    let output: Box<dyn Write> = if output == "-" { Box::new(io::stdout().lock()) } else { Box::new(File::create(output)?) };
    let output = BufWriter::new(output);
    let size = match command.as_str() {
        "compress" => scheat::compress_stream(input, output, &scheat::Options::new().level(level).threads(threads))?,
        "decompress" => scheat::decompress_stream(input, output, &scheat::DecompressOptions::new().threads(threads))?,
        _ => return Err(USAGE.into()),
    };
    eprintln!("{size} bytes written");
    Ok(())
}

fn main() -> ExitCode {
    match run() {
        Ok(()) => ExitCode::SUCCESS,
        Err(e) => {
            eprintln!("{e}");
            ExitCode::FAILURE
        }
    }
}
