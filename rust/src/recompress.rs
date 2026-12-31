//! The recompression layer: finds compressed streams inside the data (ZIP, PDF,
//! PNG, gzip, JPEG, GIF, base64 ...), replaces them by their uncompressed
//! content, and records how to rebuild every one of them bit for bit.

use crate::bits::*;
use crate::common::*;
use crate::deflate::*;
use crate::filters::ByteSet;
use crate::gif::*;
use crate::jpeg::*;
use crate::media::*;
use crate::thread::*;
use std::ops::Range;
use std::sync::Mutex;
use std::sync::atomic::{AtomicUsize, Ordering};

const K_DEFLATE: u8 = 0;
const K_ZLIB: u8 = 1;
const K_PNG: u8 = 2;
const K_JPEG: u8 = 3;
const K_GIF: u8 = 4;
const K_BASE64: u8 = 5;
const K_COUNT: u8 = 6;
const MIN_RAW: usize = 32;
/// Streams are processed in parallel batches of this much work.
const BATCH: usize = 2 << 20;

#[derive(Clone, Default)]
struct Stream {
    /// Place in the original data.
    org: usize,
    orglen: usize,
    /// Size of the replacement in the output.
    n: usize,
    /// Deflate: size of the bare stream.
    comp: usize,
    /// Extra memory needed to rebuild it.
    scratch: u64,
    /// The replacement (compressing) or the rebuilt bytes (decompressing).
    raw: Vec<u8>,
    /// Decompressing: place of the replacement.
    off: usize,
    /// IDAT size, JPEG size, base64 line length.
    a: u32,
    /// Scanlines, if PNG filters were undone.
    row: u32,
    bpp: u32,
    /// Compressing only: pixels without PNG filters.
    hrow: u32,
    hbpp: u32,
    kind: u8,
    wbits: u8,
    preset: u8,
    cmf: u8,
    flg: u8,
    /// JPEG fill bit, GIF code size, base64 line ending.
    p: u8,
    ok: bool,
    newbatch: bool,
}

// ---------- PNG ----------

fn paeth(a: i32, b: i32, c: i32) -> i32 {
    let p = a + b - c;
    let (x, y, z) = ((p - a).abs(), (p - b).abs(), (p - c).abs());
    if x <= y && x <= z {
        a
    } else if y <= z {
        b
    } else {
        c
    }
}
/// Prediction of the pixel byte at `k`, `x` bytes into its row.
#[inline(always)]
fn png_pred(f: u8, px: &[u8], k: usize, x: usize, row: usize, bpp: usize) -> u8 {
    let a = if x >= bpp { px[k - bpp] } else { 0 };
    let b = if k >= row { px[k - row] } else { 0 };
    match f {
        1 => a,
        2 => b,
        3 => ((a as u32 + b as u32) / 2) as u8,
        4 => {
            let c = if x >= bpp && k >= row { px[k - row - bpp] } else { 0 };
            paeth(a as i32, b as i32, c as i32) as u8
        }
        _ => 0,
    }
}
/// Scanlines (filter type + filtered bytes) -> all filter types, then plain pixels.
fn png_unfilter(raw: &[u8], row: usize, bpp: usize) -> Option<Vec<u8>> {
    let h = raw.len() / (row + 1);
    if raw.iter().step_by(row + 1).any(|&f| f > 4) {
        return None;
    }
    let mut o = vec![0; raw.len()];
    let (types, px) = o.split_at_mut(h);
    let mut k = 0;
    for (t, line) in types.iter_mut().zip(raw.chunks_exact(row + 1)) {
        *t = line[0];
        for (x, &v) in line[1..].iter().enumerate() {
            px[k] = v.wrapping_add(png_pred(line[0], px, k, x, row, bpp));
            k += 1;
        }
    }
    Some(o)
}
fn png_refilter(t: &[u8], row: usize, bpp: usize) -> Vec<u8> {
    let (types, px) = t.split_at(t.len() / (row + 1));
    let mut o = Vec::with_capacity(t.len());
    let mut k = 0;
    for &f in types {
        o.push(f);
        for x in 0..row {
            o.push(px[k].wrapping_sub(png_pred(f, px, k, x, row, bpp)));
            k += 1;
        }
    }
    o
}
/// Joins the consecutive IDAT chunks at `p`: their content, end and size. They must be
/// equally long, except for the last one. `seen`: bytes looked at.
fn png_gather(b: &[u8], p: usize, seen: &mut usize) -> Option<(Vec<u8>, usize, u32)> {
    let n = b.len();
    let first = be32(b, p);
    let (mut last, mut q) = (first, p);
    let mut z = Vec::new();
    while q + 12 <= n && has(b, q + 4, b"IDAT") {
        let l = be32(b, q);
        *seen = q - p + 12;
        if l as usize > n - q - 12 || l == 0 || (q > p && last != first) || l > first {
            return None;
        }
        *seen += l as usize;
        let body = &b[q + 4..q + 8 + l as usize];
        if crc32(body) != be32(b, q + 8 + l as usize) {
            return None;
        }
        z.extend_from_slice(&body[4..]);
        last = l;
        q += 12 + l as usize;
    }
    if z.is_empty() { None } else { Some((z, q, first)) }
}

// ---------- PDF ----------

/// The number behind the first `key` in `b`, or 0.
fn pdf_num(b: &[u8], key: &[u8]) -> u32 {
    let to = b.len();
    let Some(i) = (0..to.saturating_sub(key.len())).find(|&i| b[i..].starts_with(key)) else { return 0 };
    let mut v = 0;
    for &x in b[i + key.len()..].iter().skip_while(|&&x| x == b' ') {
        if !x.is_ascii_digit() || v >= 100000 {
            break;
        }
        v = v * 10 + (x - b'0') as u32;
    }
    v
}
/// An image XObject tells its size in the dictionary in front of the stream.
fn pdf_image(b: &[u8], at: usize, s: &mut Stream) {
    let mut from = at.saturating_sub(1500);
    if let Some(i) = (from + 4..=at).rev().find(|&i| &b[i - 3..i] == b"obj") {
        from = i;
    }
    let (w, h) = (pdf_num(&b[from..at], b"/Width") as u64, pdf_num(&b[from..at], b"/Height") as u64);
    if w == 0 || h == 0 {
        return;
    }
    for p in [1, 3, 4] {
        if w * p * h == s.n as u64 {
            (s.hrow, s.hbpp) = ((w * p) as u32, p as u32);
            return;
        }
        if (w * p + 1) * h == s.n as u64 {
            (s.row, s.bpp) = ((w * p) as u32, p as u32);
            return;
        }
    }
}

// ---------- base64 ----------

static B64: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
/// Value of a base64 character; 255: not one.
static B64VAL: [u8; 256] = {
    let mut t = [255; 256];
    let mut i = 0;
    while i < 64 {
        t[B64[i] as usize] = i as u8;
        i += 1;
    }
    t
};
#[inline(always)]
fn is_b64(x: u8) -> bool {
    B64VAL[x as usize] != 255
}
/// Encoded size of `n` bytes.
fn b64_len(n: usize, line: usize, crlf: bool) -> usize {
    let c = n.div_ceil(3) * 4;
    c + if line != 0 && c != 0 { (c - 1) / line * (1 + crlf as usize) } else { 0 }
}
/// `out` has the right size.
fn b64_encode(s: &[u8], line: usize, crlf: bool, out: &mut [u8]) {
    let mut o = Out::new(out);
    let mut col = 0;
    for q in s.chunks(3) {
        let get = |i: usize| q.get(i).map_or(0, |&x| x as u32);
        let v = get(0) << 16 | get(1) << 8 | get(2);
        for k in 0..4 {
            if line != 0 && col == line {
                if crlf {
                    o.push(b'\r');
                }
                o.push(b'\n');
                col = 0;
            }
            o.push(if k > q.len() { b'=' } else { B64[(v >> (18 - 6 * k) & 63) as usize] });
            col += 1;
        }
    }
}
/// Text at `b[i]` that is certainly base64: long, varied, regular lines. The decoded
/// data is in `s.raw`. `seen`: characters looked at.
fn b64_find(b: &[u8], i: usize, s: &mut Stream, seen: &mut usize) -> bool {
    let n = b.len();
    let run = |from: usize, max: usize| b[from..].iter().take(max).take_while(|&&x| is_b64(x)).count();
    let mut line = run(i, usize::MAX);
    let mut p = i + line;
    let mut crlf = false;
    *seen = line;
    if line < 60 {
        return false;
    }
    let mut kinds = ByteSet::default();
    kinds.add(&b[i..p.min(i + 512)]);
    if line >= 256 {
        line = 0;
    } else {
        if b.get(p) == Some(&b'=') || line > 128 || line % 4 != 0 {
            return false;
        }
        crlf = has(b, p, b"\r\n");
        let eol: &[u8] = if crlf { b"\r\n" } else { b"\n" };
        if !has(b, p, eol) {
            return false;
        }
        while p < n {
            // further lines
            let q = p + eol.len();
            if p >= i + 1024 && kinds.len() < 40 {
                return false; // `kinds` is final: lists of hashes and the like
            }
            if !has(b, p, eol) {
                break;
            }
            let l = run(q, line);
            if l == 0 {
                break;
            }
            if p < i + 1024 {
                kinds.add(&b[q..q + l]);
            }
            p = q + l;
            *seen = p - i;
            if l < line {
                break;
            }
        }
    }
    if kinds.len() < 40 {
        return false;
    }
    // padding, then whole groups of four only
    let end = p + b[p..].iter().take(2).take_while(|&&x| x == b'=').count();
    let chars = b[i..end].iter().filter(|&&x| x != b'\r' && x != b'\n').count();
    if chars % 4 != 0 || chars < 256 {
        return false;
    }
    let mut o = Vec::with_capacity(chars / 4 * 3);
    let (mut acc, mut cnt) = (0u32, 0);
    for v in b[i..p].iter().map(|&x| B64VAL[x as usize]).filter(|&v| v != 255) {
        acc = acc << 6 | v as u32;
        cnt += 1;
        if cnt == 4 {
            o.extend_from_slice(&acc.to_be_bytes()[1..]);
            cnt = 0;
            acc = 0;
        }
    }
    match cnt {
        2 => o.push((acc >> 4) as u8),
        3 => o.extend_from_slice(&[(acc >> 10) as u8, (acc >> 2) as u8]),
        _ => {}
    }
    if cnt == 1 || b64_len(o.len(), line, crlf) != end - i {
        return false;
    }
    let mut again = vec![0; end - i];
    b64_encode(&o, line, crlf, &mut again);
    if again != b[i..end] {
        return false;
    }
    s.n = o.len();
    s.a = line as u32;
    s.p = crlf as u8;
    s.org = i;
    s.orglen = end - i;
    s.raw = o;
    true
}

// ---------- finding streams ----------

fn zlib_header_at(h: &[u8]) -> bool {
    h.len() >= 2 && h[0] & 15 == 8 && h[0] >> 4 < 8 && be16(h, 0) % 31 == 0 && h[1] & 32 == 0
}

/// First bytes of everything [`scan`] looks for, except for base64 and PNG chunks.
static STARTS: [bool; 256] = {
    let mut t = [false; 256];
    let mut i = 0;
    while i < 8 {
        t[i << 4 | 8] = true; // zlib
        i += 1;
    }
    t[0x89] = true;
    t[b'G' as usize] = true;
    t[b'P' as usize] = true;
    t[0x1f] = true;
    t[0xff] = true;
    t[0x2c] = true;
    t
};

/// Failed attempts are normal, but crafted data must not make them quadratic: after a
/// budget proportional to the input is used up, only the streams found so far count.
/// `parts`: where streams may start; in later passes only in what the pass before has
/// unpacked.
fn scan(b: &[u8], parts: &[Range<usize>], max_out: usize) -> Res<Vec<Stream>> {
    let n = b.len();
    let mut st = Vec::new();
    let mut d = Df::new();
    let mut parsed = DfParsed::default();
    let (mut total, mut ihdr, mut in_gif) = (0, 0, false);
    let mut budget = n as i64 * 8 + (64 << 20);
    let mut b64_from = 0; // no base64 starts before this position
    let (mut i, mut parts) = (0, parts);
    while total < max_out && budget > 0 {
        while parts.first().is_some_and(|p| i >= p.end) {
            parts = &parts[1..];
        }
        i = i.max(match parts.first() {
            Some(p) => p.start,
            None => break,
        });
        if i + 8 >= n {
            break;
        }
        let h = &b[i..];
        let (c0, c1) = (h[0], h[1]);
        let b64_start = i >= b64_from && is_b64(c0) && (i == 0 || !is_b64(b[i - 1]));
        if !STARTS[c0 as usize] && h[4] != b'I' && !b64_start {
            i += 1; // most positions
            continue;
        }
        let mut s = Stream { wbits: 15, ..Default::default() };
        let mut q = 0; // start of a deflate stream
        let mut z = None; // the stream is not in b, but in here
        let mut found = false;

        if c0 == 0x89 && h.starts_with(b"\x89PNG\r\n\x1a\n") && i + 33 < n {
            ihdr = i + 16;
        }
        if c0 == b'G' && h.starts_with(b"GIF8") {
            in_gif = true;
        }
        if c0 == b'P' && c1 == b'K' && h[2] == 3 && h[3] == 4 && i + 30 < n && h[8] == 8 {
            q = i + 30 + le16(h, 26) as usize + le16(h, 28) as usize;
            s.kind = K_DEFLATE;
        } else if c0 == 0x1f && c1 == 0x8b && h[2] == 8 && h[3] < 32 && i + 18 < n {
            // gzip
            let f = h[3];
            q = i + 10;
            if f & 4 != 0 {
                q += 2 + le16(b, q) as usize;
            }
            for k in [8, 16] {
                if f & k != 0 {
                    // a name or a comment
                    while q < n && b[q] != 0 {
                        q += 1;
                    }
                    q += 1;
                }
            }
            if f & 2 != 0 {
                q += 2;
            }
            s.kind = K_DEFLATE;
        } else if h[4] == b'I' && h[4..].starts_with(b"IDAT") {
            let mut seen = 0;
            match png_gather(b, i, &mut seen) {
                None => budget -= seen as i64,
                Some((data, end, chunk)) => {
                    (s.orglen, s.a) = (end - i, chunk);
                    if data.len() > 6 && zlib_header_at(&data) {
                        q = 2;
                        s.kind = K_PNG;
                    }
                    z = Some(data);
                }
            }
        } else if c0 == 0xff && c1 == 0xd8 && h[2] == 0xff {
            let mut used = 0;
            let j = jpeg_parse(h, &mut used)?;
            match j {
                Some((j, head)) if used < 1 << 31 => {
                    s.kind = K_JPEG;
                    s.scratch = j.coef_bytes;
                    s.org = i;
                    s.orglen = used;
                    s.a = used as u32;
                    s.p = j.pad;
                    s.n = head.len();
                    s.raw = head;
                    found = true;
                }
                _ => budget -= used as i64,
            }
        } else if in_gif && c0 == 0x2c && i + 11 < n {
            // GIF image descriptor
            let (w, ht, flags) = (le16(h, 5) as usize, le16(h, 7) as usize, h[9]);
            let at = i + 10 + if flags & 128 != 0 { 3 << ((flags & 7) + 1) } else { 0 };
            let mut g = GifParsed::default();
            let mut effort = 0;
            if w == 0 || at >= n {
                // not an image
            } else if gif_parse(&b[at..], (max_out - total).min(w * ht + 1), &mut g) {
                s.kind = K_GIF;
                s.org = at;
                s.orglen = g.used;
                s.n = g.px.len();
                s.p = g.bits as u8;
                if flags >> 6 & 1 == 0 {
                    // not interlaced
                    (s.hrow, s.hbpp) = (w as u32, 1);
                }
                found = s.n >= MIN_RAW;
            } else {
                effort = g.used;
            }
            if !found {
                budget -= effort as i64 + 64;
            }
        } else if zlib_header_at(h) {
            q = i + 2;
            s.kind = K_ZLIB;
        }
        if !found && q == 0 && b64_start {
            let mut seen = 0;
            if h.len() >= 60 && h[..60].iter().all(|&x| is_b64(x)) && b64_find(b, i, &mut s, &mut seen) {
                s.kind = K_BASE64;
                found = true;
            } else {
                b64_from = i + seen;
                if !zlib_header_at(h) {
                    i += 1;
                    continue;
                }
            }
        }
        let from = z.as_deref().filter(|_| q != 0).unwrap_or(b);
        let tried = !found && q != 0 && q < from.len();
        if tried && d.parse(&mut parsed, &from[q..], max_out - total) && parsed.raw.len() >= MIN_RAW && parsed.used >= 24 {
            let (raw, end) = (&parsed.raw, q + parsed.used);
            s.comp = parsed.used;
            s.n = raw.len();
            found = true;
            if s.kind == K_DEFLATE {
                (s.org, s.orglen) = (q, parsed.used);
            } else {
                let ad = end + 4 <= from.len() && be32(from, end) == adler32(raw);
                (s.cmf, s.flg) = (from[q - 2], from[q - 1]);
                s.wbits = ((s.cmf >> 4) + 8).max(9);
                if s.kind == K_PNG {
                    found = ad && end + 4 == from.len();
                    s.org = i;
                    if ihdr != 0 && b[ihdr + 12] == 0 {
                        // not interlaced: undo the scanline filters
                        let (w, ht, bits, ct) = (be32(b, ihdr), be32(b, ihdr + 4), b[ihdr + 8] as u32, b[ihdr + 9] as usize);
                        let channels = [1, 0, 3, 1, 2, 0, 4].get(ct).copied().unwrap_or(0);
                        if channels != 0 && w != 0 && ht != 0 && w < 1 << 24 && bits <= 16 {
                            let row = (w as u64 * (bits * channels) as u64).div_ceil(8);
                            if (row + 1) * ht as u64 == s.n as u64 {
                                (s.row, s.bpp) = (row as u32, (bits * channels / 8).max(1));
                            }
                        }
                    }
                } else if ad {
                    (s.org, s.orglen) = (q - 2, parsed.used + 6);
                    pdf_image(b, i, &mut s);
                } else {
                    s.kind = K_DEFLATE;
                    s.wbits = 15;
                    (s.org, s.orglen) = (q, parsed.used);
                    found = s.n >= 512;
                }
            }
        }
        if !found {
            if tried {
                budget -= parsed.raw.len() as i64 + 256;
            }
            i += 1;
            continue;
        }
        total += s.n;
        i = s.org + s.orglen;
        st.push(s);
    }
    Ok(st)
}

// ---------- batches ----------

/// Splits the streams at the `newbatch` marks.
fn batches(s: &mut [Stream]) -> Vec<&mut [Stream]> {
    let mut out = Vec::new();
    let mut rest = s;
    while !rest.is_empty() {
        let k = 1 + rest[1..].iter().take_while(|s| !s.newbatch).count();
        let (a, b) = rest.split_at_mut(k);
        out.push(a);
        rest = b;
    }
    out
}

struct EncodeState {
    c: Rc<'static>,
    m: DfModel,
    gm: GifModel,
    d: Option<Df>,
    p: DfParsed,
    last: usize,
}

impl EncodeState {
    /// Takes one stream apart and rebuilds it. Only if that gives the original bytes is
    /// it accepted (`Ok(true)`) and coded. Failing is not an error.
    fn encode_stream(&mut self, b: &[u8], s: &mut Stream) -> Res<bool> {
        let org = &b[s.org..s.org + s.orglen];
        if s.kind == K_JPEG {
            let mut used = 0;
            let Some((mut j, head)) = jpeg_parse(org, &mut used)? else { return Ok(false) };
            if used != org.len() {
                return Ok(false);
            }
            let mut out = vec![0; org.len()];
            if j.write(&head, &mut out)? != org.len() || out != org {
                return Ok(false);
            }
            j.code(&mut self.c)?;
            return Ok(true);
        }
        let mut dry = Rc::dry();
        if s.kind == K_GIF {
            let (mut g, mut out) = (GifParsed::default(), vec![0; org.len()]);
            if !gif_parse(org, s.n, &mut g) {
                return Ok(false);
            }
            let n = gif_code(&mut GifModel::new(), &mut dry, &g.px, g.bits, Some(&g), Some(&mut out))?;
            if n != org.len() || out != org {
                return Ok(false);
            }
            gif_code(&mut self.gm, &mut self.c, &g.px, g.bits, Some(&g), None)?;
            s.raw = g.px;
            return Ok(true);
        }
        let z = if s.kind == K_PNG { png_gather(&b[..s.org + s.orglen], s.org, &mut 0) } else { None };
        let whole = z.as_ref().map_or(org, |(z, ..)| z);
        let start = if s.kind == K_DEFLATE { 0 } else { 2 };
        let Some(src) = whole.get(start..start + s.comp) else { return Ok(false) };
        let d = self.d.get_or_insert_with(Df::new);
        let p = &mut self.p;
        if !d.parse(p, src, s.n) {
            return Ok(false);
        }
        let wbits = s.wbits as u32;
        let preset = d.guess(p, wbits, self.last);
        s.preset = preset as u8;
        let mut out = vec![0; src.len()];
        let mut w = BitW::new(&mut out);
        d.code(&mut self.m.clone(), &mut dry, &p.raw, preset, wbits, Some((p, src)), Some(&mut w))?;
        if w.out.check().is_err() || w.out.data() != src {
            return Ok(false);
        }
        if dry.cost >> 19 >= s.comp as u64 * 12 / 100 + 4 {
            return Ok(false); // exact, but too expensive to be worth it
        }
        self.last = preset;
        d.code(&mut self.m, &mut self.c, &p.raw, preset, wbits, Some((p, src)), None)?;
        let plain = if s.row != 0 { png_unfilter(&p.raw, s.row as usize, s.bpp as usize) } else { None };
        s.raw = plain.unwrap_or_else(|| {
            (s.row, s.bpp) = (0, 0);
            std::mem::take(&mut p.raw)
        });
        Ok(true)
    }
}
/// Sets `ok` for the streams that worked out and returns their coded form.
fn encode_batch(b: &[u8], streams: &mut [Stream]) -> Res<Vec<u8>> {
    let mut x = EncodeState { c: Rc::encoder(), m: DfModel::new(), gm: GifModel::new(), d: None, p: DfParsed::default(), last: 0 };
    for s in streams {
        // base64 was checked when it was found
        s.ok = s.kind == K_BASE64
            || match x.encode_stream(b, s) {
                Err(Fail::Memory) => return Err(Fail::Memory),
                r => r == Ok(true),
            };
    }
    Ok(x.c.finish())
}

/// Rebuilds the streams of one batch, one after the other.
struct Decoder<'a> {
    c: Rc<'a>,
    m: DfModel,
    gm: GifModel,
    d: Option<Df>,
}
impl<'a> Decoder<'a> {
    fn new(input: &'a [u8]) -> Self {
        Decoder { c: Rc::decoder(input), m: DfModel::new(), gm: GifModel::new(), d: None }
    }
    /// Writes the original bytes of `s` to the start of `out` and returns their number.
    /// `t`: the replacement. Fails if there is not enough room, or if more than
    /// `max_scratch` bytes of extra memory would be needed.
    fn rebuild(&mut self, t: &[u8], s: &Stream, max_scratch: u64, out: &mut [u8]) -> Res<usize> {
        let c = &mut self.c;
        c.check()?;
        if s.row != 0 && s.n as u64 > max_scratch {
            return Err(Fail::Corrupt);
        }
        match s.kind {
            K_BASE64 => {
                let (line, crlf) = (s.a as usize, s.p != 0);
                let n = b64_len(t.len(), line, crlf);
                b64_encode(t, line, crlf, out.get_mut(..n).ok_or(Fail::Corrupt)?);
                return Ok(n);
            }
            K_JPEG => {
                let mut j = Jpeg::from_header(t, s.a as usize, s.p, max_scratch)?;
                j.code(c)?;
                return j.write(t, out);
            }
            K_GIF => return gif_code(&mut self.gm, c, t, s.p as u32, None, Some(out)),
            _ => {}
        }
        let mut w = BitW::new(out);
        let f = if s.row != 0 { Some(png_refilter(t, s.row as usize, s.bpp as usize)) } else { None };
        let raw = f.as_deref().unwrap_or(t);
        if s.kind != K_DEFLATE {
            w.out.put(&[s.cmf, s.flg]);
        }
        let d = self.d.get_or_insert_with(Df::new);
        d.code(&mut self.m, c, raw, s.preset as usize, s.wbits as u32, None, Some(&mut w))?;
        if s.kind != K_DEFLATE {
            w.out.put(&adler32(raw).to_be_bytes());
        }
        w.out.check()?;
        if s.kind == K_PNG {
            // split into IDAT chunks again: size, type, data, checksum
            w.out.spread(0, s.a as usize, 8, 4, |chunk| {
                let n = chunk.len() - 12;
                chunk[..4].copy_from_slice(&(n as u32).to_be_bytes());
                chunk[4..8].copy_from_slice(b"IDAT");
                let crc = crc32(&chunk[4..8 + n]);
                chunk[8 + n..].copy_from_slice(&crc.to_be_bytes());
            })?;
        }
        Ok(w.out.len())
    }
}

// ---------- the plan: where the streams are and how to treat them ----------

struct PlanModel {
    gap: NumModel,
    size: NumModel,
    chunk: NumModel,
    row: NumModel,
    bpp: NumModel,
    line: NumModel,
    kind: [Prob; 8],
    wbits: [Prob; 8],
    preset: [Prob; 64],
    hdr: [[Prob; 256]; 2],
    p: [Prob; 16],
    batch: Prob,
}

/// Decoding: `st` is empty, and `org` becomes the distance from the previous stream.
fn code_plan(c: &mut Rc, st: &mut Vec<Stream>) -> Res<()> {
    let mut m = PlanModel {
        gap: NumModel::INIT,
        size: NumModel::INIT,
        chunk: NumModel::INIT,
        row: NumModel::INIT,
        bpp: NumModel::INIT,
        line: NumModel::INIT,
        kind: [Prob::INIT; 8],
        wbits: [Prob::INIT; 8],
        preset: [Prob::INIT; 64],
        hdr: [[Prob::INIT; 256]; 2],
        p: [Prob::INIT; 16],
        batch: Prob::INIT,
    };
    let dec = c.decoding();
    let n = c.num(&mut m.size, st.len() as u32) as usize;
    let mut prev = 0;
    for i in 0..n {
        c.check()?;
        if dec {
            st.push(Stream::default()); // step by step: a damaged count must not allocate gigabytes
        }
        let s = &mut st[i];
        let gap = c.num(&mut m.gap, if dec { 0 } else { (s.org - prev) as u32 }) as usize;
        if dec {
            s.org = gap;
        }
        s.kind = c.tree(&mut m.kind, 3, s.kind as u32) as u8;
        if s.kind >= K_COUNT {
            return Err(Fail::Corrupt);
        }
        s.n = c.num(&mut m.size, s.n as u32) as usize;
        s.newbatch = c.prob(&mut m.batch, s.newbatch);
        if s.kind <= K_PNG {
            s.preset = c.tree(&mut m.preset, 6, s.preset as u32) as u8;
            if !df_preset_ok(s.preset as usize) {
                return Err(Fail::Corrupt);
            }
            if dec {
                s.wbits = 15; // bare deflate streams always use the full window
            }
            if s.kind != K_DEFLATE {
                s.wbits = 8 + c.tree(&mut m.wbits, 3, (s.cmf >> 4).max(1) as u32) as u8;
                s.cmf = c.tree(&mut m.hdr[0], 8, s.cmf as u32) as u8;
                s.flg = c.tree(&mut m.hdr[1], 8, s.flg as u32) as u8;
                s.row = c.num(&mut m.row, s.row);
                if s.row != 0 {
                    s.bpp = c.num(&mut m.bpp, s.bpp);
                }
                let odd = s.row != 0 && (s.n as u64 % (s.row as u64 + 1) != 0 || s.bpp == 0 || s.bpp > 8);
                if s.wbits < 9 || odd {
                    return Err(Fail::Corrupt);
                }
            }
            if s.kind == K_PNG {
                s.a = c.num(&mut m.chunk, s.a);
                if s.a == 0 {
                    return Err(Fail::Corrupt);
                }
            }
        } else {
            s.p = c.tree(&mut m.p, 4, s.p as u32) as u8;
            match s.kind {
                K_JPEG => s.a = c.num(&mut m.chunk, s.a),
                K_BASE64 => {
                    s.a = c.num(&mut m.line, s.a);
                    if s.a > 128 {
                        return Err(Fail::Corrupt);
                    }
                }
                _ if !(2..=8).contains(&s.p) => return Err(Fail::Corrupt),
                _ => {}
            }
        }
        if !dec {
            prev = s.org + s.orglen;
        }
    }
    c.check()
}

// ---------- the layer ----------

/// Returns the transformed data and the side information, or `None` if there is nothing
/// to do (then the hints are only valid if there were none before). `max_scratch` is raised
/// to the extra memory that the most demanding stream needs to be rebuilt.
/// `fresh`: where streams may start; receives the same for the next pass.
#[allow(clippy::type_complexity)]
pub(crate) fn recompress_forward(
    threads: usize,
    b: &[u8],
    max_out: usize,
    h: &mut Hints,
    fresh: &mut Vec<Range<usize>>,
    max_scratch: &mut u64,
) -> Res<Option<(Vec<u8>, Vec<u8>)>> {
    let mut st = scan(b, fresh, max_out)?;
    if st.is_empty() {
        return Ok(None);
    }
    let mut sum = 0;
    for s in &mut st {
        if sum >= BATCH {
            s.newbatch = true;
            sum = 0;
        }
        sum += if s.kind == K_JPEG { s.orglen * 8 } else { s.n };
    }
    let jobs: Vec<_> = batches(&mut st).into_iter().map(Mutex::new).collect();
    let coded = parallel_map(threads, jobs.len(), |k| encode_batch(b, &mut lock(&jobs[k])));
    let sizes: Vec<usize> = jobs.iter().map(|j| lock(j).len()).collect();
    drop(jobs);
    let mut coded = coded.into_iter().collect::<Res<Vec<Vec<u8>>>>()?;

    // drop the streams that did not work out
    let mut kept: Vec<Stream> = Vec::new();
    let mut from = st.into_iter();
    let mut sizes = sizes.into_iter();
    coded.retain(|_| {
        let before = kept.len();
        for mut s in from.by_ref().take(sizes.next().unwrap_or(0)).filter(|s| s.ok) {
            s.newbatch = before > 0 && kept.len() == before;
            if s.row != 0 {
                s.scratch = s.n as u64; // for the filtered rows
            }
            *max_scratch = s.scratch.max(*max_scratch);
            kept.push(s);
        }
        kept.len() > before
    });
    let mut st = kept;
    if st.is_empty() {
        return Ok(None);
    }

    let ed: Vec<Edit> = st.iter().map(|s| Edit { at: s.org, del: s.orglen, ins: s.n }).collect();
    h.remap(&ed);
    let (mut out, mut at) = (Vec::new(), 0);
    fresh.clear();
    for s in &mut st {
        out.extend_from_slice(&b[at..s.org]);
        let o = out.len();
        out.append(&mut s.raw);
        fresh.push(o..out.len());
        at = s.org + s.orglen;
        if s.row != 0 {
            h.add_pixels(o + s.n / (s.row as usize + 1), out.len(), s.row as usize, s.bpp as usize);
        } else if s.hrow != 0 {
            h.add_pixels(o, out.len(), s.hrow as usize, s.hbpp as usize);
        }
        s.raw = Vec::new();
    }
    out.extend_from_slice(&b[at..]);
    h.sort();

    let mut c = Rc::encoder();
    code_plan(&mut c, &mut st)?;
    let plan = c.finish();
    let mut side = Vec::new();
    put_varint(&mut side, plan.len() as u64);
    put_varint(&mut side, coded.len() as u64);
    for c in &coded {
        put_varint(&mut side, c.len() as u64);
    }
    side.extend(plan);
    for c in coded {
        side.extend(c);
    }

    // The last line of defence: undo the whole layer and compare. Whatever goes wrong in
    // here, the caller's data must survive.
    let mut org = zeroed(b.len())?;
    match recompress_inverse(threads, &out, &side, &mut org, *max_scratch) {
        Err(Fail::Memory) => Err(Fail::Memory),
        Ok(()) if org == b => Ok(Some((out, side))),
        _ => {
            h.h.clear();
            Ok(None)
        }
    }
}

/// `out`: exactly the original data. `max_scratch`: limit for the extra memory that is
/// needed to rebuild one stream.
pub(crate) fn recompress_inverse(threads: usize, t: &[u8], side: &[u8], out: &mut [u8], max_scratch: u64) -> Res<()> {
    let mut r = Rd::new(side);
    let (plan, nb) = (r.varint()?, r.varint()?);
    if nb > side.len() as u64 {
        return Err(Fail::Corrupt);
    }
    let len = (0..nb).map(|_| r.varint()).collect::<Res<Vec<u64>>>()?;
    let mut st = Vec::new();
    code_plan(&mut Rc::decoder(r.bytes(plan)?), &mut st)?;
    let (mut p, mut jpegs) = (0, 0u64);
    for s in &mut st {
        if s.org > t.len() - p || s.n > t.len() - p - s.org {
            return Err(Fail::Corrupt);
        }
        s.off = p + s.org;
        p = s.off + s.n;
        if s.kind == K_JPEG {
            // a JPEG is not smaller than its headers; this also bounds the time they can take
            jpegs += s.a as u64;
            if (s.a as usize) < s.n || jpegs > out.len() as u64 {
                return Err(Fail::Corrupt);
            }
        }
    }
    let jobs = batches(&mut st);
    if jobs.len() as u64 != nb {
        return Err(Fail::Corrupt);
    }
    let input = len.into_iter().map(|l| r.bytes(l)).collect::<Res<Vec<_>>>()?;
    if r.left() != 0 {
        return Err(Fail::Corrupt);
    }
    let org = out.len();
    let mut out = Out::new(out);
    let mut at = 0;
    if threads < 2 || jobs.len() < 2 {
        // in place, no extra memory
        for (s, input) in jobs.into_iter().zip(input) {
            let mut d = Decoder::new(input);
            for s in s {
                let end = s.off + s.n;
                out.put(&t[at..s.off]);
                out.check()?;
                out.append(|room| d.rebuild(&t[s.off..end], s, max_scratch, room))?;
                at = end;
            }
        }
    } else {
        // Every stream may use what the finished ones left. The memory for that is only
        // really taken where it is written to.
        let done = AtomicUsize::new(0);
        let jobs: Vec<_> = jobs.into_iter().zip(input).map(Mutex::new).collect();
        let results = parallel_map(threads, jobs.len(), |k| {
            let (s, input) = &mut *lock(&jobs[k]);
            let mut d = Decoder::new(input);
            let mut room = zeroed(org)?;
            for s in s.iter_mut() {
                let max = org.checked_sub(done.load(Ordering::Relaxed)).ok_or(Fail::Corrupt)?;
                let n = d.rebuild(&t[s.off..s.off + s.n], s, max_scratch, &mut room[..max])?;
                s.raw = room[..n].to_vec();
                done.fetch_add(n, Ordering::Relaxed);
            }
            Ok(())
        });
        drop(jobs);
        results.into_iter().collect::<Res<()>>()?;
        for s in st {
            out.put(&t[at..s.off]);
            out.put(&s.raw);
            at = s.off + s.n;
        }
    }
    out.put(&t[at..]);
    out.check()?;
    if out.len() != org { Err(Fail::Corrupt) } else { Ok(()) }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn base64() {
        let data: Vec<u8> = (0..1000u32).map(|i| (i.wrapping_mul(0x9E37_79B1) >> 17) as u8).collect();
        let encode = |s: &[u8], line, crlf| {
            let mut o = vec![0; b64_len(s.len(), line, crlf)];
            b64_encode(s, line, crlf, &mut o);
            o
        };
        assert_eq!(encode(b"light work.", 0, false), b"bGlnaHQgd29yay4=");
        for (n, line, crlf) in [(1000, 76, true), (999, 64, false), (998, 0, false), (228, 76, true)] {
            let text = encode(&data[..n], line, crlf);
            let mut b = b"> ".to_vec();
            b.extend_from_slice(&text);
            b.extend_from_slice(b"\r\n--");
            let mut s = Stream::default();
            assert!(b64_find(&b, 2, &mut s, &mut 0), "{n} {line}");
            assert_eq!((&s.raw[..], s.org, s.orglen), (&data[..n], 2, text.len()));
        }
        let hashes = ("0123456789abcdef".repeat(4) + "\n").repeat(1000);
        let mut seen = 0;
        assert!(!b64_find(hashes.as_bytes(), 0, &mut Stream::default(), &mut seen));
        assert!((1024..1100).contains(&seen));
    }

    #[test]
    fn png_filters() {
        for (row, bpp) in [(1, 1), (12, 4), (30, 3), (7, 8)] {
            let raw: Vec<u8> = (0..(row + 1) * 20).map(|i| if i % (row + 1) == 0 { (i / (row + 1) % 5) as u8 } else { (i * i >> 3) as u8 }).collect();
            let px = png_unfilter(&raw, row, bpp).unwrap();
            assert_eq!(png_refilter(&px, row, bpp), raw);
        }
        assert!(png_unfilter(&[5, 1, 2], 2, 1).is_none());
    }

    #[test]
    fn nothing_to_do() {
        let (mut h, mut coef) = (Hints::default(), 0);
        for b in [&b""[..], b"PK\x03\x04", &[0; 5000]] {
            assert!(matches!(recompress_forward(1, b, 1 << 20, &mut h, &mut std::iter::once(0..b.len()).collect(), &mut coef), Ok(None)));
        }
        assert!(recompress_inverse(1, b"abc", b"", &mut [0; 3], 0).is_err());
    }
}
