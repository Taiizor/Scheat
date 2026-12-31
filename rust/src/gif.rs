//! GIF: LZW decoding and exact re-encoding.
//!
//! GIF image data: LZW codes in sub-blocks. The region starts at the byte holding
//! the minimum code size and ends with the block terminator.

use crate::bits::*;
use crate::common::*;

pub(crate) struct GifModel {
    clear: [Prob; 2],
    hash: Box<[u32; 16384]>,
    /// Places taken in `hash`.
    used: Vec<u16>,
}
impl GifModel {
    pub(crate) fn new() -> GifModel {
        // clear codes are rare, unless the table is full
        GifModel { clear: [Prob { fast: 1000, slow: 1000 }, Prob::INIT], hash: boxed(0), used: Vec::new() }
    }
    /// Files can ask for this after every code, so it must not take time for an almost empty table.
    fn clear_hash(&mut self) {
        if self.used.len() > 1000 {
            self.hash.fill(0);
        } else {
            for &h in &self.used {
                self.hash[h as usize & 16383] = 0;
            }
        }
        self.used.clear();
    }
}

#[derive(Default)]
pub(crate) struct GifParsed {
    pub(crate) px: Vec<u8>,
    /// Number of codes before each clear code.
    clear: Vec<u32>,
    pub(crate) bits: u32,
    /// Bytes covered; after a failure: effort spent.
    pub(crate) used: usize,
}

/// Returns false if `b` does not start with image data we can rebuild; then only `p.used` counts.
pub(crate) fn gif_parse(b: &[u8], max_px: usize, p: &mut GifParsed) -> bool {
    *p = GifParsed::default();
    let n = b.len();
    if n < 4 || b[0] < 2 || b[0] > 8 {
        return false;
    }
    // sub-blocks: all full except the last one
    let mut z = Vec::new();
    let mut i = 1;
    loop {
        if i >= n {
            return false;
        }
        let l = b[i] as usize;
        if l == 0 {
            break;
        }
        if i + 1 + l >= n || (l < 255 && b[i + 1 + l] != 0) {
            return false;
        }
        z.extend_from_slice(&b[i + 1..i + 1 + l]);
        i += 1 + l;
        p.used = i;
    }
    if z.len() < 16 {
        return false;
    }
    p.used = i + 1;
    p.bits = b[0] as u32;
    if !lzw_decode(&z, max_px, p) || p.px.is_empty() {
        *p = GifParsed { used: p.used + p.px.len(), ..Default::default() };
        return false;
    }
    true
}

fn lzw_decode(z: &[u8], max_px: usize, p: &mut GifParsed) -> bool {
    let (mut prefix, mut len, mut suffix) = (vec![0u16; 4096], vec![0u16; 4096], vec![0u8; 4096]);
    let clear = 1u32 << p.bits;
    let eoi = clear + 1;
    let (mut next, mut codes, mut size) = (eoi + 1, 0, p.bits + 1);
    let mut prev: Option<u32> = None;
    let mut r = BitR::new(z, 0);
    for k in 0..clear as usize {
        len[k] = 1;
        suffix[k] = k as u8;
    }
    loop {
        let c = r.get(size);
        if r.bad {
            return false;
        }
        if c == clear {
            p.clear.push(codes);
            next = eoi + 1;
            size = p.bits + 1;
            prev = None;
            continue;
        }
        if c == eoi {
            return true;
        }
        if c > next || (c == next && (prev.is_none() || next >= 4096)) || (prev.is_none() && c >= clear) {
            return false;
        }
        codes += 1;
        // c == next: the string that is just being defined, prev and its own first byte
        let mut x = if c < next { c } else { prev.unwrap_or(0) } as usize;
        let l = len[x] as usize + (c == next) as usize;
        let start = p.px.len();
        if start + l > max_px {
            return false;
        }
        p.px.resize(start + l, 0);
        let string = &mut p.px[start..];
        for o in string[..len[x] as usize].iter_mut().rev() {
            *o = suffix[x];
            x = prefix[x] as usize;
        }
        let first = string[0];
        if c == next {
            string[l - 1] = first;
        }
        if let Some(prev) = prev {
            if next < 4096 {
                let at = next as usize;
                prefix[at] = prev as u16;
                suffix[at] = first;
                len[at] = len[prev as usize] + 1;
                next += 1;
            }
        }
        if next == 1 << size && size < 12 {
            size += 1;
        }
        prev = Some(c);
    }
}

/// Replays a greedy LZW encoder; only the moments of the clear codes are coded. If
/// `out` is given, the image data is written to it. Returns its size.
pub(crate) fn gif_code(m: &mut GifModel, c: &mut Rc, px: &[u8], bits: u32, given: Option<&GifParsed>, out: Option<&mut [u8]>) -> Res<usize> {
    let write = out.is_some();
    let mut w = BitW::new(out.unwrap_or(&mut []));
    w.out.push(bits as u8);
    let n = px.len();
    let clear = 1u32 << bits;
    let eoi = clear + 1;
    // next: size of the encoder's table, seen: the decoder's
    let (mut next, mut seen, mut codes) = (eoi + 1, eoi + 1, 0u32);
    let (mut i, mut ci, mut size, mut fresh) = (0, 0, bits + 1, true);
    m.clear_hash();
    loop {
        // a clear code here? (always asked, usually answered as expected)
        while c.prob(&mut m.clear[(next >= 4096 || codes == 0) as usize], given.is_some_and(|p| p.clear.get(ci) == Some(&codes))) {
            ci += 1;
            w.put(clear, size);
            next = eoi + 1;
            seen = eoi + 1;
            size = bits + 1;
            fresh = true;
            m.clear_hash();
            c.check()?;
            if write {
                w.out.check()?;
            }
        }
        if i >= n {
            break;
        }
        let mut code = px[i] as u32;
        i += 1;
        while i < n {
            // longest known string
            let key = code << 8 | px[i] as u32; // entries are never 0: codes start above 5
            let mut h = (key.wrapping_mul(0x9E37_79B1) >> 18) as usize;
            while m.hash[h & 16383] != 0 && m.hash[h & 16383] >> 12 != key {
                h += 1;
            }
            h &= 16383;
            let e = &mut m.hash[h];
            if *e == 0 {
                if next < 4096 {
                    *e = key << 12 | next;
                    m.used.push(h as u16);
                }
                next += 1;
                break;
            }
            code = *e & 4095;
            i += 1;
        }
        w.put(code & ((1 << size) - 1), size);
        codes += 1;
        if !fresh && seen < 4096 {
            seen += 1;
        }
        fresh = false;
        if seen == 1 << size && size < 12 {
            size += 1;
        }
    }
    w.put(eoi, size);
    w.align();
    c.check()?;
    if !write {
        return Ok(0);
    }
    w.out.check()?;
    w.out.spread(1, 255, 1, 0, |block| block[0] = (block.len() - 1) as u8)?;
    w.out.push(0);
    w.out.check()?;
    Ok(w.out.len())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn roundtrip() {
        // enough varied pixels to fill the table several times
        let px: Vec<u8> = (0..60000u32).map(|i| (i.wrapping_mul(i) >> 9 & 15) as u8).collect();
        let given = GifParsed { clear: vec![0, 5000, 5000, 9000], ..Default::default() };
        let (mut c, mut gif) = (Rc::encoder(), vec![0; 100_000]);
        let n = gif_code(&mut GifModel::new(), &mut c, &px, 4, Some(&given), Some(&mut gif)).unwrap();
        gif.truncate(n);
        let coded = c.finish();
        let mut p = GifParsed::default();
        assert!(gif_parse(&gif, px.len(), &mut p));
        assert!(p.px == px && p.bits == 4 && p.used == gif.len() && p.clear == given.clear);
        assert!(!gif_parse(&gif, px.len() - 1, &mut p));
        assert!(!gif_parse(&gif[..gif.len() - 1], px.len(), &mut p));
        let mut out = vec![0; n];
        assert_eq!(gif_code(&mut GifModel::new(), &mut Rc::decoder(&coded), &px, 4, None, Some(&mut out)), Ok(n));
        assert!(out == gif);
        assert!(gif_code(&mut GifModel::new(), &mut Rc::decoder(&coded), &px, 4, None, Some(&mut out[1..])).is_err());
    }
}
