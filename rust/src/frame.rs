//! Frames: transformations, segments, parallel jobs, header, public API.
//! The format is described in docs/FORMAT.md of the main repository.

use crate::analyse::*;
use crate::arm64::*;
use crate::bwt::*;
use crate::common::*;
use crate::filters::*;
use crate::lz::*;
use crate::media::*;
use crate::mix::*;
use crate::recompress::*;
use crate::sampled::*;
use crate::split::*;
use crate::thread::*;
use crate::{DecompressOptions, Error, FrameInfo, Options};
use std::borrow::Cow;
use std::io::{Read, Write};
use std::ops::Range;
use std::sync::{Mutex, OnceLock};

const FORMAT_VERSION: u8 = 1;
const F_ARCHIVE: u8 = 1;
const F_STORED: u8 = 2;
/// Has layers that versions before 1.2 do not know.
const F_LAYERS: u8 = 4;
/// Has layer 6 or segments of machine code: since 1.3.
const F_CODE: u8 = 8;
/// Has sorted text, or a model that skips: since 1.5.
const F_TEXT: u8 = 16;
/// Transformed data of one frame.
const T_MAX: u64 = 1 << 31;
const SIG_GROUP: usize = 1 << 20;
const MAX_GROUPS: usize = 256;
const MAX_LAYERS: u64 = 8;
const TAB_BITS_MAX: u32 = 22;
/// MiB; far more than any valid frame needs.
const MEMORY_MAX: u64 = 65536;
/// Largest input of one frame. Bigger data is stored as several frames.
pub(crate) const FRAME_MAX: usize = 1 << 30;
const FRAME_MIN: usize = 65536;
/// More than any header needs.
pub(crate) const HEADER_MAX: usize = 32;

const LAYER_RECOMPRESS: u8 = 1;
const LAYER_BRANCH: u8 = 2;
pub(crate) const LAYER_DEDUP: u8 = 3;
const LAYER_SPLIT: u8 = 4;
pub(crate) const LAYER_COPIES: u8 = 5;
const LAYER_ARM64: u8 = 6;

const CODEC_LZ: u8 = 0;
const CODEC_LITE: u8 = 1;
const CODEC_FULL: u8 = 2;
const CODEC_MAX: u8 = 3;
/// Added to the three before it.
const CODEC_SKIP: u8 = 4;

struct Level {
    codec: u8,
    effort: usize,
    tab_bits: u32,
    recompress: bool,
    signals: bool,
    /// Look for text that is better sorted.
    text: bool,
    group: usize,
    max_groups: usize,
    frame: usize,
}
#[rustfmt::skip]
static LEVELS: [Level; 10] = [
    Level { codec: CODEC_LZ,                effort: 0, tab_bits: 0,  recompress: false, signals: false, text: false, group: 1 << 30,  max_groups: 1,  frame: 64 << 20 },
    Level { codec: CODEC_LZ,                effort: 1, tab_bits: 0,  recompress: false, signals: false, text: false, group: 4 << 20,  max_groups: 64, frame: 64 << 20 },
    Level { codec: CODEC_LZ,                effort: 2, tab_bits: 0,  recompress: true,  signals: false, text: false, group: 4 << 20,  max_groups: 64, frame: 64 << 20 },
    Level { codec: CODEC_LZ,                effort: 3, tab_bits: 0,  recompress: true,  signals: true,  text: false, group: 8 << 20,  max_groups: 64, frame: 64 << 20 },
    Level { codec: CODEC_LZ,                effort: 4, tab_bits: 0,  recompress: true,  signals: true,  text: false, group: 8 << 20,  max_groups: 64, frame: 64 << 20 },
    Level { codec: CODEC_LZ,                effort: 5, tab_bits: 0,  recompress: true,  signals: true,  text: false, group: 16 << 20, max_groups: 64, frame: 256 << 20 },
    Level { codec: CODEC_SKIP | CODEC_LITE, effort: 0, tab_bits: 18, recompress: true,  signals: true,  text: true,  group: 1 << 19,  max_groups: 32, frame: 256 << 20 },
    Level { codec: CODEC_SKIP | CODEC_FULL, effort: 0, tab_bits: 18, recompress: true,  signals: true,  text: false, group: 1 << 19,  max_groups: 32, frame: 256 << 20 },
    Level { codec: CODEC_SKIP | CODEC_FULL, effort: 0, tab_bits: 19, recompress: true,  signals: true,  text: false, group: 4 << 20,  max_groups: 8,  frame: 256 << 20 },
    Level { codec: CODEC_SKIP | CODEC_MAX, effort: 0, tab_bits: 20, recompress: true,  signals: true,  text: false, group: 1 << 30,  max_groups: 1,  frame: 512 << 20 },
];
pub(crate) fn default_frame_size(level: u8) -> usize {
    LEVELS[level.min(9) as usize].frame
}

// ---------- segment lists and groups ----------

struct Job {
    kind: u8,
    /// Part of the list of this kind.
    seg: Range<usize>,
    bytes: usize,
}
/// Sorted text: a part of the list, `bytes` long, whose sections are the jobs from `job` on.
struct Block {
    seg: Range<usize>,
    bytes: usize,
    job: usize,
}
/// How the transformed data is coded.
struct Plan {
    n: usize,
    kind: Vec<u8>,
    par: Vec<u32>,
    codec: u8,
    effort: usize,
    tab_bits: u32,
    /// Segment numbers of every kind.
    list: [Vec<u32>; SEG_KINDS],
    bytes: [usize; SEG_KINDS],
    groups: [usize; SEG_KINDS],
    /// Segments coded before the groups fork.
    warm: usize,
    job: Vec<Job>,
    /// The groups of sorted text.
    block: Vec<Block>,
    model_bytes: usize,
}
/// The transformed data, shared by all jobs.
enum Data<'a> {
    Encode(&'a [u8]),
    Decode(Mutex<&'a mut [u8]>),
}

/// Parameter of the segment that continues the same recording.
fn next_par(kind: u8, par: u32) -> u32 {
    if kind != SEG_MONO && kind != SEG_STEREO {
        return par;
    }
    let frame = frame_bytes(kind, par);
    let seg = SEG as u32;
    par & (sig_phase(1) - 1) | sig_phase(((par >> 15) + frame * seg - seg) % frame)
}

impl Plan {
    fn new(n: usize, kind: Vec<u8>, par: Vec<u32>) -> Plan {
        let mut p = Plan {
            n,
            kind,
            par,
            codec: 0,
            effort: 0,
            tab_bits: 0,
            list: Default::default(),
            bytes: [0; SEG_KINDS],
            groups: [0; SEG_KINDS],
            warm: 0,
            job: Vec::new(),
            block: Vec::new(),
            model_bytes: 0,
        };
        for i in 0..p.kind.len() {
            let k = p.kind[i] as usize;
            p.list[k].push(i as u32);
            p.bytes[k] += p.segment(i as u32).len();
        }
        p
    }
    /// The place of a segment.
    fn segment(&self, i: u32) -> Range<usize> {
        let a = i as usize * SEG;
        a..(a + SEG).min(self.n)
    }
    /// Does segment `b` continue segment `a` of the same kind?
    fn continues(&self, a: u32, b: u32) -> bool {
        b == a + 1 && self.par[b as usize] == next_par(self.kind[a as usize], self.par[a as usize])
    }
    fn add_job(&mut self, kind: u8, seg: Range<usize>) {
        let bytes = self.list[kind as usize][seg.clone()].iter().map(|&i| self.segment(i).len()).sum();
        self.job.push(Job { kind, seg, bytes });
    }
    /// Order: warm-up, sorted text, signals, general groups. Everything but the general groups can
    /// start at once; returns how many jobs that are.
    fn make_jobs(&mut self) -> usize {
        let mut first = 0;
        if self.warm > 0 {
            self.add_job(SEG_GEN, 0..self.warm);
        }
        let (all, blocks) = (self.list[SEG_TEXT as usize].len(), self.groups[SEG_TEXT as usize]);
        for b in 0..blocks {
            let seg = all * b / blocks..all * (b + 1) / blocks;
            let (count, job) = (seg.len(), self.job.len());
            let sections = count.div_ceil(SECTION);
            for i in 0..sections {
                self.add_job(SEG_TEXT, seg.start + count * i / sections..seg.start + count * (i + 1) / sections);
            }
            let bytes = self.job[job..].iter().map(|j| j.bytes).sum();
            self.block.push(Block { seg, bytes, job });
        }
        for k in (SEG_GEN..SEG_RAW).rev() {
            let w = if k == SEG_GEN { self.warm } else { 0 };
            let (m, groups) = (self.list[k as usize].len() - w, self.groups[k as usize]);
            if k == SEG_GEN {
                first = self.job.len();
            }
            for g in 0..groups {
                self.add_job(k, w + m * g / groups..w + m * (g + 1) / groups);
            }
        }
        let (all, groups) = (self.list[0].len(), self.groups[0]);
        self.model_bytes = if groups > 0 { (self.warm + (all - self.warm).div_ceil(groups)) * SEG } else { 0 };
        first
    }
    /// The memory figure of the header: content, plus the larger of the two stages of
    /// decoding (coding the segments; undoing the layers). `scratch`: extra memory for
    /// rebuilding the most demanding stream.
    fn memory_mib(&self, content: u64, layers: &[Layer], scratch: u64) -> u64 {
        let mut coding = 0;
        if self.groups[0] > 0 {
            let model = match self.codec {
                CODEC_LZ => LZ_MEMORY,
                _ => mix_memory(self.model_bytes, (self.codec & 3) as usize - 1, self.tab_bits, self.codec & CODEC_SKIP != 0),
            };
            coding = self.bytes[0] as u64 / self.groups[0] as u64 + if self.warm > 0 { 2 * model } else { model };
        }
        let text = SEG_TEXT as usize;
        if let Some(block) = self.bytes[text].checked_div(self.groups[text]) {
            coding = coding.max(bwt_memory((block + SEG) as u64));
        }
        let m = coding + if layers.is_empty() { 0 } else { self.n as u64 };
        let stage = (0..layers.len()).map(|i| layer_memory(layers, i, self.n)).max().unwrap_or(0);
        (content + m.max(stage + scratch)).div_ceil(1 << 20)
    }

    fn gather(&self, data: &Data, seg: &[u32], to: &mut [u8]) {
        let copy = |t: &[u8], to: &mut [u8]| {
            for (&i, to) in seg.iter().zip(to.chunks_mut(SEG)) {
                let from = &t[self.segment(i)];
                to[..from.len()].copy_from_slice(from);
            }
        };
        match data {
            Data::Encode(t) => copy(t, to),
            Data::Decode(t) => copy(&lock(t), to),
        }
    }
    /// Runs job `n`. Encoding: returns the coded data. Decoding: `input` is the coded
    /// data, and the result goes to `data`. The warm-up leaves its model in `model`. `text`:
    /// for every block, where its decoder starts, and when encoding, the block after sorting.
    fn run_job(&self, n: usize, data: &Data, input: Option<&[u8]>, model: &OnceLock<Mix>, text: &[OnceLock<(Vec<u8>, [u32; ROWS])>]) -> Res<Vec<u8>> {
        let job = &self.job[n];
        let seg = &self.list[job.kind as usize][job.seg.clone()];
        let mut c = match input {
            Some(input) => Rc::decoder(input),
            None => Rc::encoder(),
        };
        let fork = self.warm > 0 && job.kind == SEG_GEN && n > 0;
        let pre = if fork { self.warm * SEG } else { 0 };
        let mut s = zeroed(pre + job.bytes)?;
        if fork {
            self.gather(data, &self.list[0][..self.warm], &mut s);
        }
        if !c.decoding() && job.kind != SEG_TEXT {
            self.gather(data, seg, &mut s[pre..]);
        }
        // neighbours that continue each other are coded in one go: pixel rows go on
        let stretches = || {
            let mut k = 0;
            seg.chunk_by(|&a, &b| self.continues(a, b)).map(move |part| {
                let a = pre + k * SEG;
                k += part.len();
                (a, (pre + k * SEG).min(pre + job.bytes), self.par[part[0] as usize])
            })
        };
        if job.kind == SEG_TEXT {
            let Some((b, block)) = self.block.iter().enumerate().rfind(|(_, b)| b.job <= n) else { unreachable!() };
            if let (Some((t, row)), false) = (text[b].get(), c.decoding()) {
                s.copy_from_slice(&t[(job.seg.start - block.seg.start) * SEG..][..job.bytes]);
                if n == block.job {
                    row.iter().for_each(|&r| _ = c.bits(32, r));
                }
            } else if n == block.job {
                let _ = text[b].set((Vec::new(), std::array::from_fn(|_| c.bits(32, 0))));
            }
            bwt_code(&mut c, &mut s)?;
        } else if job.kind != SEG_GEN {
            let mut g = Sig::new();
            for (a, end, par) in stretches() {
                g.code(&mut c, &mut s, a, end, job.kind, par, false)?;
            }
        } else if self.codec == CODEC_LZ {
            match input {
                Some(_) => lz_decode(&mut c, &mut s)?,
                None => lz_encode(&mut c, &s, self.effort),
            }
        } else {
            let mut m = match model.get() {
                Some(m) if fork => m.try_clone()?,
                _ => Mix::new(self.model_bytes, (self.codec & 3) as usize - 1, self.tab_bits, self.codec & CODEC_SKIP != 0)?,
            };
            for (a, end, par) in stretches() {
                m.code(&mut c, &mut s, a, end, par)?;
            }
            if self.warm > 0 && !fork {
                let _ = model.set(m);
            }
        }
        if let Data::Decode(t) = data {
            let mut t = lock(t);
            for (&i, from) in seg.iter().zip(s[pre..].chunks(SEG)) {
                t[self.segment(i)].copy_from_slice(from);
            }
        }
        Ok(c.finish())
    }
    /// `first`: see [`Plan::make_jobs`]. `input`: the streams to decode, if decoding.
    fn run_jobs(&self, threads: usize, first: usize, data: &Data, input: &[&[u8]]) -> Res<Vec<Vec<u8>>> {
        let model = OnceLock::new();
        let text: Vec<OnceLock<(Vec<u8>, [u32; ROWS])>> = self.block.iter().map(|_| OnceLock::new()).collect();
        if let Data::Encode(t) = data {
            let sorted = parallel_map(threads, text.len(), |b| {
                let mut s = zeroed(self.block[b].bytes)?;
                self.gather(&Data::Encode(t), &self.list[SEG_TEXT as usize][self.block[b].seg.clone()], &mut s);
                bwt_sort(&s)
            });
            for (to, sorted) in text.iter().zip(sorted) {
                let _ = to.set(sorted?);
            }
        }
        let run = |range: Range<usize>| {
            let results = parallel_map(threads, range.len(), |i| {
                let n = range.start + i;
                self.run_job(n, data, input.get(n).copied(), &model, &text)
            });
            results.into_iter().collect::<Res<Vec<_>>>()
        };
        let mut out = run(0..first)?;
        for (block, text) in self.block.iter().zip(&text) {
            if let (Data::Decode(t), Some((_, row))) = (data, text.get()) {
                bwt_restore(threads, &mut lock(t), &self.list[SEG_TEXT as usize][block.seg.clone()], block.bytes, row)?;
            }
        }
        out.extend(run(first..self.job.len())?);
        Ok(out)
    }
}

// ---------- header ----------

struct Header {
    level: u8,
    flags: u8,
    content: u64,
    body: u64,
    /// MiB.
    memory: u64,
}
impl Header {
    fn put(&self, o: &mut Vec<u8>) {
        let at = o.len();
        o.extend_from_slice(b"SCHT");
        o.push(FORMAT_VERSION << 4 | self.level);
        o.push(self.flags);
        put_varint(o, self.content);
        put_varint(o, self.body);
        put_varint(o, self.memory);
        let x = xxh64(&o[at..]);
        o.extend_from_slice(&x.to_le_bytes()[..2]);
    }
    /// The header at the start of `b`, and its size.
    fn get(b: &[u8]) -> Result<(Header, usize), Error> {
        let n = b.len();
        if b[..n.min(4)] != b"SCHT"[..n.min(4)] {
            return Err(Error::Format);
        }
        if n < 6 {
            return Err(Error::Truncated);
        }
        if b[4] >> 4 != FORMAT_VERSION {
            return Err(Error::Version);
        }
        let mut p = 6;
        let mut v = [0u64; 3];
        for v in &mut v {
            for s in (0..).step_by(7) {
                let &x = b.get(p).ok_or(Error::Truncated)?;
                if s > 42 {
                    return Err(Error::Corrupt);
                }
                *v |= ((x & 127) as u64) << s;
                p += 1;
                if x < 128 {
                    break;
                }
            }
        }
        let check = b.get(p..p + 2).ok_or(Error::Truncated)?;
        if *check != xxh64(&b[..p]).to_le_bytes()[..2] {
            return Err(Error::Corrupt);
        }
        let (level, flags) = (b[4] & 15, b[5]);
        if flags & !(F_ARCHIVE | F_STORED | F_LAYERS | F_CODE | F_TEXT) != 0 {
            return Err(Error::Version); // features we do not know
        }
        let [content, body, memory] = v;
        if level > 9 || content > FRAME_MAX as u64 || memory > MEMORY_MAX {
            return Err(Error::Corrupt);
        }
        Ok((Header { level, flags, content, body, memory }, p + 2))
    }
}
pub(crate) fn frame_info(b: &[u8]) -> Result<FrameInfo, Error> {
    let (h, size) = Header::get(b)?;
    Ok(FrameInfo { content_size: h.content, frame_size: size as u64 + h.body, memory: h.memory << 20, level: h.level, archive: h.flags & F_ARCHIVE != 0 })
}

// ---------- layers ----------

/// A transformation: `org` is the size of the data before it.
struct Layer<'a> {
    id: u8,
    org: usize,
    side_len: u64,
    side: Cow<'a, [u8]>,
}
/// Memory that layer `i` needs while it is undone: its data and, unless that is the
/// content, its result. `tn`: size of the data after all layers.
fn layer_memory(l: &[Layer], i: usize, tn: usize) -> u64 {
    let data = l.get(i + 1).map_or(tn, |l| l.org);
    data as u64 + if i > 0 && l[i].id != LAYER_BRANCH { l[i].org as u64 } else { 0 }
}

// ---------- compression ----------

fn store_frame(src: &[u8], level: u8) -> Vec<u8> {
    let n = src.len();
    let mut out = Vec::with_capacity(n + HEADER_MAX + 8);
    Header { level, flags: F_STORED, content: n as u64, body: n as u64 + 8, memory: 0 }.put(&mut out);
    out.extend_from_slice(src);
    out.extend_from_slice(&xxh64(src).to_le_bytes());
    out
}

/// Groups for that many bytes of general data.
fn group_count(l: &Level, bytes: usize) -> usize {
    let mut g = (bytes / l.group).min(l.max_groups);
    if l.codec != CODEC_LZ && g > 4 {
        g = g.min((bytes >> 23 & !3).max(4)); // 8 MB each; a multiple of 4 keeps 2 or 4 threads busy to the end
    }
    g.max(1)
}

fn compress_frame(src: &[u8], level: u8, threads: usize, recompress: bool) -> Res<Vec<u8>> {
    let l = &LEVELS[level as usize];
    let n = src.len();
    if level == 0 || n < 16 {
        return Ok(store_frame(src, level));
    }

    // 1. transformations
    let mut layers: Vec<Layer> = Vec::new();
    let push = |layers: &mut Vec<Layer>, id, org, side: Vec<u8>| layers.push(Layer { id, org, side_len: side.len() as u64, side: Cow::Owned(side) });
    let mut hints = Hints::default();
    let mut cur = Cow::Borrowed(src);
    let mut scratch = 0;
    let mut fresh: Vec<Range<usize>> = std::iter::once(0..n).collect();
    // the decoder refuses anything larger
    let cap = T_MAX.min(n as u64 * 64 + (64 << 20) + SEG as u64);
    if l.recompress && recompress {
        for _ in 0..3 {
            let cn = cur.len();
            if cn as u64 >= cap {
                break;
            }
            let max_out = (cap - cn as u64).min(1 << 30) as usize;
            let Some((t, side)) = recompress_forward(threads, &cur, max_out, &mut hints, &mut fresh, &mut scratch)? else { break };
            push(&mut layers, LAYER_RECOMPRESS, cn, side);
            cur = Cow::Owned(t);
        }
    }
    if l.signals {
        media_scan(&cur, &mut hints);
        hints.sort();
    }
    if let Some((t, side)) = arm64_forward(threads, &cur, &mut hints)? {
        push(&mut layers, LAYER_ARM64, cur.len(), side);
        cur = Cow::Owned(t);
    }
    if let Some((t, side)) = split_forward(threads, &cur, &mut hints) {
        push(&mut layers, LAYER_SPLIT, cur.len(), side);
        cur = Cow::Owned(t);
    }
    if let Some((id, t, side)) = dedup_forward(&cur, group_count(l, cur.len()), &mut hints) {
        push(&mut layers, id, cur.len(), side);
        cur = Cow::Owned(t);
    }
    let cur = &cur[..];

    // 2. how is each segment modelled?
    let mixing = l.codec != CODEC_LZ;
    let (mut kind, mut par) = analyse(threads, &Analysis { s: cur, hints: &hints, mixing, signals: l.signals })?;
    if l.text {
        find_text(threads, cur, &mut kind, &mut par, (l.codec & 3) as usize - 1, l.tab_bits)?;
    }
    let mut p = Plan::new(cur.len(), kind, par);
    (p.codec, p.effort, p.tab_bits) = (l.codec, l.effort, l.tab_bits);

    // 3. groups that can be coded in parallel
    let (count, bytes) = (p.list[0].len(), p.bytes[0]);
    let g = group_count(l, bytes);
    p.groups[0] = if count > 0 { g } else { 0 };
    if mixing && g > 1 {
        // learn once, then fork: a twelfth of the data, 256 KB to 2 MB
        p.warm = (count / 12).clamp(8, 64);
        if p.warm + g > count {
            p.warm = 0;
            p.groups[0] = 1;
        }
    }
    for k in SEG_MONO as usize..SEG_RAW as usize {
        p.groups[k] = if p.list[k].is_empty() { 0 } else { (p.bytes[k] / SIG_GROUP).clamp(1, MAX_GROUPS) };
    }
    p.groups[SEG_TEXT as usize] = p.list[SEG_TEXT as usize].len().div_ceil(BLOCK);
    let first = p.make_jobs();
    let coded = p.run_jobs(threads, first, &Data::Encode(cur), &[])?;

    // 4. write it all down
    let mut b = Vec::new();
    put_varint(&mut b, layers.len() as u64);
    for l in &layers {
        b.push(l.id);
        put_varint(&mut b, l.org as u64);
        put_varint(&mut b, l.side_len);
    }
    put_varint(&mut b, cur.len() as u64);
    // runs of segments: kind, count, parameter
    let all: Vec<u32> = (0..p.kind.len() as u32).collect();
    for run in all.chunk_by(|&i, &k| p.kind[i as usize] == p.kind[k as usize] && p.continues(i, k)) {
        let kind = p.kind[run[0] as usize];
        put_varint(&mut b, (run.len() as u64 - 1) << 3 | kind as u64);
        if kind < SEG_RAW {
            put_varint(&mut b, p.par[run[0] as usize] as u64);
        }
    }
    if count > 0 {
        b.push(p.codec << 5 | p.tab_bits as u8);
        put_varint(&mut b, p.warm as u64);
    }
    for k in (0..SEG_KINDS).filter(|&k| k != SEG_RAW as usize) {
        if !p.list[k].is_empty() {
            put_varint(&mut b, p.groups[k] as u64);
        }
    }
    for c in &coded {
        put_varint(&mut b, c.len() as u64);
    }
    let parts = layers.iter().map(|l| &l.side[..]).chain(coded.iter().map(|c| &c[..]));
    let total = b.len() + parts.clone().map(<[u8]>::len).sum::<usize>() + p.bytes[SEG_RAW as usize] + 8;
    if total >= n + 8 {
        return Ok(store_frame(src, level));
    }
    let mut out = Vec::with_capacity(total + HEADER_MAX);
    let memory = p.memory_mib(n as u64, &layers, scratch);
    let mut flags = 0;
    if layers.iter().any(|l| l.id == LAYER_SPLIT || l.id == LAYER_COPIES) {
        flags |= F_LAYERS;
    }
    if layers.iter().any(|l| l.id == LAYER_ARM64) || p.kind.iter().zip(&p.par).any(|(&k, &p)| k == SEG_GEN && p >= PAR_CODE) {
        flags |= F_CODE;
    }
    if !p.block.is_empty() || (count > 0 && p.codec & CODEC_SKIP != 0) {
        flags |= F_TEXT;
    }
    Header { level, flags, content: n as u64, body: total as u64, memory }.put(&mut out);
    out.extend(b);
    for part in parts {
        out.extend_from_slice(part);
    }
    for &i in &p.list[SEG_RAW as usize] {
        out.extend_from_slice(&cur[p.segment(i)]);
    }
    out.extend_from_slice(&xxh64(src).to_le_bytes());
    Ok(out)
}

// ---------- decompression ----------

/// `b`: the body without the content check, `dst`: exactly the content.
fn decompress_body(b: &[u8], h: &Header, threads: usize, dst: &mut [u8]) -> Res<()> {
    const BAD: Res<()> = Err(Fail::Corrupt);
    let content = dst.len();
    if h.flags & F_STORED != 0 {
        if b.len() != content {
            return BAD;
        }
        dst.copy_from_slice(b);
        return Ok(());
    }
    let mut r = Rd::new(b);
    let nl = r.varint()?;
    if nl > MAX_LAYERS {
        return BAD;
    }
    let cap = T_MAX.min(content as u64 * 64 + (64 << 20) + SEG as u64);
    let mut layers = Vec::new();
    for i in 0..nl {
        let (id, org, side_len) = (r.u8()?, r.varint()?, r.varint()?);
        let need = match id {
            LAYER_RECOMPRESS..=LAYER_DEDUP => 0,
            LAYER_SPLIT | LAYER_COPIES => F_LAYERS,
            LAYER_ARM64 => F_CODE,
            _ => return BAD,
        };
        if h.flags & need != need || org > cap || (i == 0 && org != content as u64) {
            return BAD;
        }
        layers.push(Layer { id, org: org as usize, side_len, side: Cow::Borrowed(&[]) });
    }
    let tn = r.varint()?;
    if tn > cap || (nl == 0 && tn != content as u64) {
        return BAD;
    }
    let tn = tn as usize;

    let nseg = tn.div_ceil(SEG);
    let (mut kind, mut par) = (Vec::new(), Vec::new());
    while kind.len() < nseg {
        let v = r.varint()?;
        let (count, k) = ((v >> 3) + 1, (v & 7) as u8);
        if k as usize >= SEG_KINDS || count > (nseg - kind.len()) as u64 || (k == SEG_TEXT && h.flags & F_TEXT == 0) {
            return BAD;
        }
        let mut q = 0;
        if k < SEG_RAW {
            q = u32::try_from(r.varint()?).map_err(|_| Fail::Corrupt)?;
            let ok = match k {
                SEG_GEN if q >= PAR_CODE => h.flags & F_CODE != 0 && code_par_ok(q),
                SEG_GEN => q >> 14 == 0 || q & 16383 >= 32,
                _ => sig_par_ok(k, q),
            };
            if !ok {
                return BAD;
            }
        }
        for _ in 0..count {
            kind.push(k);
            par.push(q);
            q = next_par(k, q);
        }
    }
    let mut p = Plan::new(tn, kind, par);
    let count = p.list[0].len();
    if count > 0 {
        let v = r.u8()?;
        (p.codec, p.tab_bits) = (v >> 5, v as u32 & 31);
        let w = r.varint()?;
        let lz = p.codec == CODEC_LZ;
        let known = p.codec <= CODEC_MAX || (p.codec > CODEC_SKIP && h.flags & F_TEXT != 0);
        if !known || p.tab_bits > TAB_BITS_MAX || (!lz && p.tab_bits < 10) || w > count as u64 || (lz && w != 0) {
            return BAD;
        }
        p.warm = w as usize;
    }
    for k in (0..SEG_KINDS).filter(|&k| k != SEG_RAW as usize) {
        let count = p.list[k].len();
        if count > 0 {
            let g = r.varint()?;
            let warm = if k == 0 { p.warm } else { 0 };
            if g == 0 || g > MAX_GROUPS as u64 || g as usize + warm > count || (k == SEG_TEXT as usize && count > g as usize * BLOCK) {
                return BAD;
            }
            p.groups[k] = g as usize;
        }
    }
    let first = p.make_jobs();
    // the header must not understate the memory: callers rely on it for their limit
    if p.memory_mib(content as u64, &layers, 0) > h.memory {
        return BAD;
    }
    let sizes = p.job.iter().map(|_| r.varint()).collect::<Res<Vec<u64>>>()?;
    for l in &mut layers {
        l.side = Cow::Borrowed(r.bytes(l.side_len)?);
    }
    let input = sizes.into_iter().map(|l| r.bytes(l)).collect::<Res<Vec<_>>>()?;
    if p.bytes[SEG_RAW as usize] != r.left() {
        return BAD;
    }
    let mut own = zeroed(if nl > 0 { tn } else { 0 })?;
    let t = if nl > 0 { &mut own[..] } else { &mut *dst };
    for &i in &p.list[SEG_RAW as usize] {
        let to = &mut t[p.segment(i)];
        to.copy_from_slice(r.bytes(to.len() as u64)?);
    }
    p.run_jobs(threads, first, &Data::Decode(Mutex::new(t)), &input)?;

    let mut t = own;
    for (i, l) in layers.iter().enumerate().rev() {
        if l.id == LAYER_BRANCH {
            if l.org != t.len() {
                return BAD;
            }
            branch_inverse(&mut t, &l.side)?;
            if i == 0 {
                dst.copy_from_slice(&t);
            }
            continue;
        }
        let mut o = zeroed(if i > 0 { l.org } else { 0 })?;
        let to = if i > 0 { &mut o[..] } else { &mut *dst };
        if l.id == LAYER_DEDUP || l.id == LAYER_COPIES {
            dedup_inverse(l.id, &t, &l.side, to)?;
        } else if l.id == LAYER_SPLIT {
            split_inverse(&t, &l.side, to)?;
        } else if l.id == LAYER_ARM64 {
            arm64_inverse(&t, &l.side, to)?;
        } else {
            let max_scratch = (h.memory << 20).saturating_sub(content as u64 + layer_memory(&layers, i, tn));
            recompress_inverse(threads, &t, &l.side, to, max_scratch)?;
        }
        t = o;
    }
    Ok(())
}

/// Decodes one frame into `dst`, which has the size given in the header.
fn open_frame(body: &[u8], h: &Header, o: &DecompressOptions, dst: &mut [u8]) -> Result<(), Error> {
    let (body, check) = body.split_at(body.len() - 8);
    let mut threads = fix_threads(o.threads);
    if let (Some(max), true) = (o.max_memory, h.memory > 0) {
        // every thread needs models of its own
        threads = usize::try_from(max / (h.memory << 20)).map_or(threads, |fit| threads.min(fit.max(1)));
    }
    decompress_body(body, h, threads, dst)?;
    if check != xxh64(dst).to_le_bytes() {
        return Err(Error::Checksum);
    }
    Ok(())
}

// ---------- public API ----------

fn fix_threads(t: usize) -> usize {
    (if t == 0 { cpu_count() } else { t }).min(MAX_THREADS)
}
/// Settings after replacing the defaults: level, threads, frame size.
fn fix_options(o: &Options) -> Result<(u8, usize, usize), Error> {
    let frame = o.frame_size.unwrap_or(0);
    if o.level > 9 || frame > FRAME_MAX {
        return Err(Error::InvalidArgument);
    }
    let frame = if frame == 0 { default_frame_size(o.level) } else { frame.max(FRAME_MIN) };
    Ok((o.level, fix_threads(o.threads), frame))
}
pub(crate) fn compress(src: &[u8], o: &Options) -> Result<Vec<u8>, Error> {
    let (level, threads, frame) = fix_options(o)?;
    if src.len() <= frame {
        return Ok(compress_frame(src, level, threads, o.recompress)?);
    }
    let mut out = Vec::new();
    for part in src.chunks(frame) {
        out.extend(compress_frame(part, level, threads, o.recompress)?);
    }
    Ok(out)
}

/// Checks the header at the start of `b` against the limits. `done`: content of the
/// frames before it. Returns the header and its size.
fn check_frame(b: &[u8], done: u64, o: &DecompressOptions) -> Result<(Header, usize), Error> {
    let (h, size) = Header::get(b)?;
    if h.body < 8 {
        return Err(Error::Corrupt);
    }
    if o.max_output.is_some_and(|m| done + h.content > m) || o.max_memory.is_some_and(|m| h.memory << 20 > m) {
        return Err(Error::Limit);
    }
    Ok((h, size))
}
pub(crate) fn decompress(b: &[u8], o: &DecompressOptions) -> Result<Vec<u8>, Error> {
    if b.is_empty() {
        return Err(Error::Truncated);
    }
    let (mut frames, mut total, mut rest) = (Vec::new(), 0u64, b);
    while !rest.is_empty() {
        let (h, size) = check_frame(rest, total, o)?;
        if h.body > (rest.len() - size) as u64 {
            return Err(Error::Truncated);
        }
        let (body, next) = rest[size..].split_at(h.body as usize);
        total += h.content;
        frames.push((h, body));
        rest = next;
    }
    let mut out = zeroed(usize::try_from(total).map_err(|_| Error::OutOfMemory)?)?;
    let mut dst = &mut out[..];
    for (h, body) in frames {
        let (part, next) = dst.split_at_mut(h.content as usize);
        open_frame(body, &h, o, part)?;
        dst = next;
    }
    Ok(out)
}

pub(crate) fn compress_stream(mut input: impl Read, mut output: impl Write, o: &Options) -> Result<u64, Error> {
    let (level, threads, frame) = fix_options(o)?;
    let (mut buf, mut written) = (Vec::new(), 0);
    loop {
        buf.clear();
        input.by_ref().take(frame as u64).read_to_end(&mut buf)?;
        if buf.is_empty() && written > 0 {
            break;
        }
        let out = compress_frame(&buf, level, threads, o.recompress)?;
        output.write_all(&out)?;
        written += out.len() as u64;
        if buf.len() < frame {
            break;
        }
    }
    output.flush()?;
    Ok(written)
}

pub(crate) fn decompress_stream(mut input: impl Read, mut output: impl Write, o: &DecompressOptions) -> Result<u64, Error> {
    let (mut buf, mut done) = (Vec::new(), 0);
    // makes `buf` hold `n` bytes, or everything that is left; it only grows as data arrives
    let mut fill = |buf: &mut Vec<u8>, n: usize| input.by_ref().take(n.saturating_sub(buf.len()) as u64).read_to_end(buf);
    loop {
        fill(&mut buf, HEADER_MAX)?;
        let (h, size) = check_frame(&buf, done, o)?;
        if h.body > (FRAME_MAX + (1 << 20)) as u64 {
            return Err(Error::Corrupt); // no encoder makes a frame larger than its content
        }
        let end = size + h.body as usize;
        fill(&mut buf, end)?;
        let body = buf.get(size..end).ok_or(Error::Truncated)?;
        let mut out = zeroed(h.content as usize)?;
        open_frame(body, &h, o, &mut out)?;
        output.write_all(&out)?;
        done += h.content;
        buf.drain(..end);
        fill(&mut buf, 1)?;
        if buf.is_empty() {
            break;
        }
    }
    output.flush()?;
    Ok(done)
}
