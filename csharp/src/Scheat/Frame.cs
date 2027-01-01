// Frames: transformations, segments, parallel jobs, header (frame.c).
// The format is described in docs/FORMAT.md.
// Copyright (c) 2026 Taiizor. MIT License.
using System;
using System.Collections.Concurrent;
using static Scheat.Common;

namespace Scheat;

/// <summary>The start of a frame.</summary>
internal struct Header
{
    public int Level, Flags;
    public long Content, Body, Memory;      /* Memory: MiB */
    public int Size;                        /* of the header itself */
}

internal static unsafe class Frame
{
    public const int FRAME_MAX = 1 << 30;   /* largest input of one frame */
    public const int HEADER_MAX = 32;
    public const int F_ARCHIVE = 1;
    private const int F_STORED = 2;
    private const int F_LAYERS = 4;         /* has layers that versions before 1.2 do not know */
    private const int F_CODE = 8;           /* has layer 6 or segments of machine code: since 1.3 */
    private const int F_TEXT = 16;          /* has sorted text, or a model that skips: since 1.5 */
    private const uint FORMAT_VERSION = 1;
    private const long T_MAX = 1L << 31;    /* transformed data of one frame */
    private const long SIG_GROUP = 1 << 20;
    private const int MAX_GROUPS = 256, MAX_LAYERS = 8, TAB_BITS_MAX = 22;
    private const long MEMORY_MAX = 65536;  /* MiB; far more than any valid frame needs */
    private const int CODEC_LZ = 0, CODEC_LITE = 1, CODEC_FULL = 2, CODEC_MAX = 3, CODEC_SKIP = 4; /* the last one is added to the three before it */
    private const int LAYER_RECOMPRESS = 1, LAYER_BRANCH = 2, LAYER_DEDUP = Dedup.LONG, LAYER_SPLIT = 4, LAYER_COPIES = Dedup.COPIES, LAYER_ARM64 = 6;

    private readonly record struct Level(int Codec, int Effort, int TabBits, bool Recompress, bool Signals, bool Dedup, bool Text, long Group, int MaxGroups, int Frame);
    private static readonly Level[] LEVELS = [
        /*  codec                   eff tab  rec    sig    ded    text   group     groups frame */
        new(CODEC_LZ,               0,  0,   false, false, false, false, 0,        1,     64 << 20),
        new(CODEC_LZ,               1,  0,   false, false, true,  false, 4 << 20,  64,    64 << 20),
        new(CODEC_LZ,               2,  0,   true,  false, true,  false, 4 << 20,  64,    64 << 20),
        new(CODEC_LZ,               3,  0,   true,  true,  true,  false, 8 << 20,  64,    64 << 20),
        new(CODEC_LZ,               4,  0,   true,  true,  true,  false, 8 << 20,  64,    64 << 20),
        new(CODEC_LZ,               5,  0,   true,  true,  true,  false, 16 << 20, 64,    256 << 20),
        new(CODEC_SKIP | CODEC_LITE, 0,  18,  true,  true,  true,  true,  1 << 19,  32,    256 << 20),
        new(CODEC_SKIP | CODEC_FULL, 0,  18,  true,  true,  true,  false, 1 << 19,  32,    256 << 20),
        new(CODEC_SKIP | CODEC_FULL, 0,  19,  true,  true,  true,  false, 4 << 20,  8,     256 << 20),
        new(CODEC_SKIP | CODEC_MAX, 0,  20,  true,  true,  true,  false, 1 << 30,  1,     512 << 20),
    ];
    public static int DefaultSize(int level) => LEVELS[level].Frame;

    // ---------- segment lists and groups ----------
    private sealed class Job
    {
        public int Kind, I0, Cnt;           /* segments: list[Kind][I0 .. I0 + Cnt) */
        public long Bytes;
        public Buf Out = new();             /* compressing: the coded stream */
        public int In, InN;                 /* decompressing: its place */
        public Block? Block;                /* of sorted text, whose jobs are the sections, */
        public int At;                      /* starting at this segment of the block */
    }
    /// <summary>A part of the sorted text that is sorted as a whole: list[SEG_TEXT][I0 .. I0 + Cnt).</summary>
    private sealed class Block
    {
        public int I0, Cnt, Bytes;
        public byte[] Sorted = [];
        public readonly uint[] Rows = new uint[Bwt.ROWS];
    }
    private sealed class Plan
    {
        public ArraySegment<byte> T;
        public long N;
        public int Nseg;
        public byte[] Kind = [];
        public uint[] Par = [];
        public int Codec, Effort, TabBits;
        public byte[]? In;                  /* decompressing: the body */
        public readonly int[][] List = new int[SEG_KINDS][];
        public readonly long[] Bytes = new long[SEG_KINDS];
        public readonly int[] Groups = new int[SEG_KINDS];
        public int Warm;                    /* segments coded before the groups fork */
        public Job[] Job = [];
        public int Njob;
        public Block[] Blocks = [];
        public long ModelBytes;
        public Mix? Model;                  /* after the warm-up, cloned by every group */
        public readonly ConcurrentBag<Mix> Spare = []; /* clones that are no longer needed */

        public int Cnt(int kind) => List[kind].Length;
        public int SegLen(int i) => (int)Math.Min(SEG, N - (long)i * SEG);
    }

    private static void ListSegments(Plan p)
    {
        int[] cnt = new int[SEG_KINDS];
        foreach (byte k in p.Kind) cnt[k]++;
        for (int k = 0; k < SEG_KINDS; k++) { p.List[k] = new int[cnt[k]]; cnt[k] = 0; }
        for (int i = 0; i < p.Nseg; i++)
        {
            int k = p.Kind[i];
            p.List[k][cnt[k]++] = i;
            p.Bytes[k] += p.SegLen(i);
        }
    }
    private static void AddJob(Plan p, int kind, long i0, long i1)
    {
        Job j = p.Job[p.Njob++] = new Job { Kind = kind, I0 = (int)i0, Cnt = (int)(i1 - i0) };
        for (long i = i0; i < i1; i++) j.Bytes += p.SegLen(p.List[kind][i]);
    }
    /// <summary>Order: warm-up, sorted text, signals, general groups. Everything but the general groups can start at once: returns the
    /// number of those jobs.</summary>
    private static int MakeJobs(Plan p)
    {
        int total = 1 + p.Cnt(SEG_TEXT) / Bwt.SECTION, first = 0;
        for (int k = 0; k < SEG_KINDS; k++) total += p.Groups[k];
        p.Job = new Job[total];
        if (p.Warm != 0) AddJob(p, SEG_GEN, 0, p.Warm);
        p.Blocks = new Block[p.Groups[SEG_TEXT]];
        for (int b = 0; b < p.Blocks.Length; b++)
        {
            long all = p.Cnt(SEG_TEXT), i0 = all * b / p.Blocks.Length, i1 = all * (b + 1) / p.Blocks.Length, sections = (i1 - i0 + Bwt.SECTION - 1) / Bwt.SECTION;
            Block x = p.Blocks[b] = new Block { I0 = (int)i0, Cnt = (int)(i1 - i0) };
            for (long i = 0; i < sections; i++)
            {
                AddJob(p, SEG_TEXT, i0 + x.Cnt * i / sections, i0 + x.Cnt * (i + 1) / sections);
                Job j = p.Job[p.Njob - 1];
                j.Block = x;
                j.At = (int)(x.Cnt * i / sections);
                x.Bytes += (int)j.Bytes;
            }
        }
        for (int k = SEG_RAW - 1; k >= SEG_GEN; k--)
        {
            long w = k == SEG_GEN ? p.Warm : 0, m = p.Cnt(k) - w, G = p.Groups[k];
            if (k == SEG_GEN) first = p.Njob;
            for (long g = 0; g < G; g++) AddJob(p, k, w + m * g / G, w + m * (g + 1) / G);
        }
        int gen = p.Groups[SEG_GEN];
        p.ModelBytes = gen != 0 ? (long)(p.Warm + (p.Cnt(SEG_GEN) - p.Warm + gen - 1) / gen) * SEG : 0;
        return first;
    }

    private static void Gather(Plan p, ReadOnlySpan<int> seg, Span<byte> to)
    {
        for (int i = 0; i < seg.Length; i++) p.T.AsSpan((int)((long)seg[i] * SEG), p.SegLen(seg[i])).CopyTo(to[(int)((long)i * SEG)..]);
    }
    private static void Scatter(Plan p, ReadOnlySpan<int> seg, ReadOnlySpan<byte> from)
    {
        for (int i = 0; i < seg.Length; i++) from.Slice((int)((long)i * SEG), p.SegLen(seg[i])).CopyTo(p.T.AsSpan((int)((long)seg[i] * SEG)));
    }
    /// <summary>Parameter of the segment that continues the same recording.</summary>
    private static uint NextPar(int kind, uint par)
    {
        if (kind is not (SEG_MONO or SEG_STEREO)) return par;
        uint frame = ((par & Sig.S24) != 0 ? 3u : 2u) * (kind == SEG_STEREO ? 2u : 1u);
        return (par & (Sig.PHASE(1) - 1)) | Sig.PHASE(((par >> 15) + frame * SEG - SEG) % frame);
    }
    private static bool Continues(Plan p, int a, int b) => b == a + 1 && p.Par[b] == NextPar(p.Kind[a], p.Par[a]);

    private static void RunJob(Plan p, int n)
    {
        Job j = p.Job[n];
        bool dec = p.In != null;
        Rc c = dec ? Rc.StartDec(p.In!, j.In, j.InN) : Rc.StartEnc();
        bool fork = p.Warm != 0 && j.Kind == SEG_GEN && n > 0;
        long pre = fork ? (long)p.Warm * SEG : 0;
        ReadOnlySpan<int> list = p.List[j.Kind], seg = list.Slice(j.I0, j.Cnt);
        if (pre + j.Bytes > Array.MaxLength) Env.Fail(ScheatErrorCode.OutOfMemory);
        byte[] data = GC.AllocateUninitializedArray<byte>((int)(pre + j.Bytes));
        if (fork) Gather(p, list[..p.Warm], data);
        if (!dec && j.Kind == SEG_TEXT) j.Block!.Sorted.AsSpan(j.At * (int)SEG, data.Length).CopyTo(data);
        else if (!dec) Gather(p, seg, data.AsSpan((int)pre));
        fixed (byte* s = data)
        {
            if (j.Kind == SEG_GEN && p.Codec == CODEC_LZ)
            {
                if (dec) Lz.Decode(c, s, j.Bytes);
                else Lz.Encode(c, s, j.Bytes, p.Effort);
            }
            else if (j.Kind == SEG_TEXT)
            {
                uint[] rows = j.Block!.Rows;
                for (int i = 0; i < rows.Length && j.At == 0; i++) rows[i] = c.Bits(32, rows[i]);
                Bwt.Code(c, s, data.Length);
            }
            else if (j.Kind == SEG_GEN)
            {
                p.Spare.TryTake(out Mix? spare);
                Mix m = fork ? new Mix(p.Model!, spare) : new Mix(p.ModelBytes, (p.Codec & 3) - CODEC_LITE, p.TabBits, (p.Codec & CODEC_SKIP) != 0);
                for (int i = 0, k; i < seg.Length; i = k)
                { /* merge equal neighbours: pixel rows go on */
                    k = i + 1;
                    while (k < seg.Length && Continues(p, seg[k - 1], seg[k])) k++;
                    m.Code(c, s, pre + (long)i * SEG, Math.Min(pre + (long)k * SEG, pre + j.Bytes), p.Par[seg[i]]);
                }
                if (fork) p.Spare.Add(m);
                else if (p.Warm != 0) p.Model = m;
            }
            else
            {
                Sig g = new();
                for (int i = 0, k; i < seg.Length; i = k)
                {
                    k = i + 1;
                    while (k < seg.Length && Continues(p, seg[k - 1], seg[k])) k++;
                    g.Code(c, s, (long)i * SEG, Math.Min((long)k * SEG, j.Bytes), j.Kind, p.Par[seg[i]], false);
                }
            }
        }
        if (dec) Scatter(p, seg, data.AsSpan((int)pre));
        c.Finish();
        j.Out = c.Out;
    }
    private static void RunJobs(Env e, Plan p, int first)
    {
        if (p.In == null)
        {
            Pool.Parallel(e, p.Blocks.Length, i =>
            {
                Block x = p.Blocks[i];
                byte[] s = GC.AllocateUninitializedArray<byte>(x.Bytes);
                Gather(p, p.List[SEG_TEXT].AsSpan(x.I0, x.Cnt), s);
                x.Sorted = Bwt.Sort(s, s.Length, x.Rows);
            });
        }
        Pool.Parallel(e, first, i => RunJob(p, i));
        foreach (Block x in p.Blocks)
        {
            x.Sorted = [];
            if (p.In != null) Bwt.Restore(e, p.T, p.List[SEG_TEXT], x.I0, x.Cnt, x.Bytes, x.Rows);
        }
        Pool.Parallel(e, p.Njob - first, i => RunJob(p, first + i));
        p.Model = null;
        p.Spare.Clear();
    }

    // ---------- header ----------
    private static void PutHeader(Buf o, int level, int flags, long content, long body, long memory)
    {
        int at = o.N;
        o.Put("SCHT"u8);
        o.U8(FORMAT_VERSION << 4 | (uint)level);
        o.U8((uint)flags);
        o.Varint((ulong)content);
        o.Varint((ulong)body);
        o.Varint((ulong)memory);
        ulong x = Xxh64(o.Span[at..]);
        o.U8((uint)x & 255);
        o.U8((uint)(x >> 8) & 255);
    }
    /// <summary>Returns <see cref="ScheatErrorCode.None"/> if there is a valid header at the start of b.</summary>
    public static ScheatErrorCode GetHeader(ReadOnlySpan<byte> b, out Header h)
    {
        h = default;
        int n = b.Length;
        if (!b[..Math.Min(n, 4)].SequenceEqual("SCHT"u8[..Math.Min(n, 4)])) return ScheatErrorCode.Format;
        if (n < 6) return ScheatErrorCode.Truncated;
        if (b[4] >> 4 != FORMAT_VERSION) return ScheatErrorCode.Version;
        h.Level = b[4] & 15;
        h.Flags = b[5];
        int p = 6;
        Span<long> v = [0, 0, 0];
        for (int k = 0; k < 3; k++)
        {
            for (int s = 0; ; s += 7)
            {
                if (p >= n) return ScheatErrorCode.Truncated;
                if (s > 42) return ScheatErrorCode.Corrupt;
                v[k] |= (long)(b[p] & 127) << s;
                if (b[p++] < 128) break;
            }
        }
        if (p + 2 > n) return ScheatErrorCode.Truncated;
        ulong x = Xxh64(b[..p]);
        if (b[p] != (x & 255) || b[p + 1] != (x >> 8 & 255)) return ScheatErrorCode.Corrupt;
        if ((h.Flags & ~(F_ARCHIVE | F_STORED | F_LAYERS | F_CODE | F_TEXT)) != 0) return ScheatErrorCode.Version; /* features we do not know */
        if (h.Level > 9 || v[0] > FRAME_MAX || v[2] > MEMORY_MAX) return ScheatErrorCode.Corrupt;
        h.Content = v[0];
        h.Body = v[1];
        h.Memory = v[2];
        h.Size = p + 2;
        return ScheatErrorCode.None;
    }

    // ---------- compression ----------
    private static void StoreFrame(ReadOnlySpan<byte> src, int level, int flags, Buf o)
    {
        o.Need((long)src.Length + HEADER_MAX + 8);
        PutHeader(o, level, flags | F_STORED, src.Length, (long)src.Length + 8, 0);
        o.Put(src);
        o.Le64(Xxh64(src));
    }
    /// <summary>Org: size before the layer; Side, At, Sn: its side information.</summary>
    private readonly record struct Layer(int Id, long Org, byte[] Side, int At, int Sn);

    /// <summary>Memory that a layer needs while it is undone: its data and, unless that is the content, its result.</summary>
    private static long LayerMemory(ReadOnlySpan<Layer> l, int i, long tn) =>
        (i + 1 < l.Length ? l[i + 1].Org : tn) + (i != 0 && l[i].Id != LAYER_BRANCH ? l[i].Org : 0);

    /// <summary>The memory figure of the header: content, plus the larger of the two stages of decoding (coding the segments;
    /// undoing the layers). scratch: extra memory for rebuilding the most demanding stream.</summary>
    private static long PlanMemory(Plan p, long content, ReadOnlySpan<Layer> l, long scratch)
    {
        long m = l.Length != 0 ? p.N : 0, coding = 0, stage = 0;
        if (p.Groups[SEG_GEN] != 0)
        {
            long model = p.Codec == CODEC_LZ ? Lz.MEMORY : Mix.Memory(p.ModelBytes, (p.Codec & 3) - CODEC_LITE, p.TabBits, (p.Codec & CODEC_SKIP) != 0);
            coding = p.Bytes[SEG_GEN] / p.Groups[SEG_GEN] + (p.Warm != 0 ? 2 * model : model);
        }
        if (p.Groups[SEG_TEXT] != 0) coding = Math.Max(coding, Bwt.Memory(p.Bytes[SEG_TEXT] / p.Groups[SEG_TEXT] + SEG));
        m += coding;
        for (int i = 0; i < l.Length; i++) stage = Math.Max(stage, LayerMemory(l, i, p.N));
        return content + Math.Max(m, stage + scratch);
    }

    /// <summary>Groups for that many bytes of general data.</summary>
    private static long GroupCount(in Level L, long bytes)
    {
        long G = Math.Min(bytes / L.Group, L.MaxGroups);
        if (L.Codec != CODEC_LZ && G > 4) G = Math.Min(G, Math.Max((bytes >> 23) & ~3L, 4)); /* 8 MB each; a multiple of 4 keeps 2 or 4 threads busy to the end */
        return Math.Max(G, 1);
    }

    /// <summary>Appends src[0, n) to o as one frame.</summary>
    public static void Compress(Env e, byte[] src, int n, int level, bool recompress, int flags, Buf o)
    {
        Level L = LEVELS[level];
        ReadOnlySpan<byte> content = src.AsSpan(0, n);
        if (level == 0 || n < 16) { StoreFrame(content, level, flags, o); return; }

        /* 1. transformations */
        Span<Layer> layer = new Layer[MAX_LAYERS];
        int nl = 0, cn = n;
        Hints hints = new();
        byte[] cur = src;                           /* never written */
        long scratch = 0;
        Part[] fresh = [new(0, n)];
        long cap = Math.Min(T_MAX, (long)n * 64 + (64 << 20) + SEG); /* the decoder refuses anything larger */
        if (L.Recompress && recompress)
        {
            for (int depth = 0; depth < 3 && cn < cap; depth++)
            {
                Buf t = new(), side = new();
                if (!Recompress.Forward(e, cur, cn, Math.Min(1 << 30, cap - cn), t, side, hints, ref fresh, ref scratch)) break;
                layer[nl++] = new Layer(LAYER_RECOMPRESS, cn, side.B, 0, side.N);
                cur = t.B;
                cn = t.N;
            }
        }
        if (L.Signals) { Media.Scan(cur.AsSpan(0, cn), hints); hints.Sort(); }
        {
            Buf t = new(), side = new();
            if (Arm64.Forward(e, cur, cn, t, side, hints))
            {
                layer[nl++] = new Layer(LAYER_ARM64, cn, side.B, 0, side.N);
                cur = t.B;
                cn = t.N;
            }
        }
        {
            Buf t = new(), side = new();
            if (Split.Forward(e, cur, cn, t, side, hints))
            {
                layer[nl++] = new Layer(LAYER_SPLIT, cn, side.B, 0, side.N);
                cur = t.B;
                cn = t.N;
            }
        }
        if (L.Dedup)
        {
            Buf t = new(), side = new();
            int id = Dedup.Forward(cur, cn, GroupCount(L, cn), t, side, hints);
            if (id != 0)
            {
                layer[nl++] = new Layer(id, cn, side.B, 0, side.N);
                cur = t.B;
                cn = t.N;
            }
        }

        /* 2. how is each segment modelled? */
        Analysis A = new(cur, cn, hints, L.Codec != CODEC_LZ, L.Signals);
        A.Run(e);
        if (L.Text) A.FindText(e, (L.Codec & 3) - CODEC_LITE, L.TabBits);
        Plan p = new()
        {
            T = new ArraySegment<byte>(cur, 0, cn),
            N = cn,
            Nseg = A.Kind.Length,
            Kind = A.Kind,
            Par = A.Par,
            Codec = L.Codec,
            Effort = L.Effort,
            TabBits = L.TabBits,
        };
        ListSegments(p);

        /* 3. groups that can be coded in parallel */
        long G = GroupCount(L, p.Bytes[SEG_GEN]);
        p.Groups[SEG_GEN] = p.Cnt(SEG_GEN) != 0 ? (int)G : 0;
        if (L.Codec != CODEC_LZ && G > 1)
        { /* learn once, then fork: a twelfth of the data, 256 KB to 2 MB */
            p.Warm = Math.Clamp(p.Cnt(SEG_GEN) / 12, 8, 64);
            if (p.Warm + G > p.Cnt(SEG_GEN)) { p.Warm = 0; p.Groups[SEG_GEN] = 1; }
        }
        for (int k = SEG_MONO; k < SEG_RAW; k++) p.Groups[k] = p.Cnt(k) != 0 ? (int)Math.Clamp(p.Bytes[k] / SIG_GROUP, 1, MAX_GROUPS) : 0;
        p.Groups[SEG_TEXT] = (p.Cnt(SEG_TEXT) + Bwt.BLOCK - 1) / Bwt.BLOCK;
        int text = p.Cnt(SEG_TEXT) != 0 || (p.Cnt(SEG_GEN) != 0 && (p.Codec & CODEC_SKIP) != 0) ? F_TEXT : 0;
        RunJobs(e, p, MakeJobs(p));

        /* 4. write it all down */
        Buf b = new();
        b.Varint((ulong)nl);
        for (int i = 0; i < nl; i++) { b.U8((uint)layer[i].Id); b.Varint((ulong)layer[i].Org); b.Varint((ulong)layer[i].Sn); }
        b.Varint((ulong)cn);
        for (int i = 0, k; i < p.Nseg; i = k)
        { /* runs of segments: kind, count, parameter */
            k = i + 1;
            while (k < p.Nseg && p.Kind[k] == p.Kind[i] && Continues(p, k - 1, k)) k++;
            b.Varint((ulong)(k - i - 1) << 3 | p.Kind[i]);
            if (p.Kind[i] < SEG_RAW) b.Varint(p.Par[i]);
        }
        if (p.Cnt(SEG_GEN) != 0)
        {
            b.U8((uint)p.Codec << 5 | (uint)p.TabBits);
            b.Varint((ulong)p.Warm);
        }
        for (int k = 0; k < SEG_KINDS; k++) if (k != SEG_RAW && p.Cnt(k) != 0) b.Varint((ulong)p.Groups[k]);
        for (int i = 0; i < p.Njob; i++) b.Varint((ulong)p.Job[i].Out.N);
        long total = b.N + p.Bytes[SEG_RAW] + 8;
        for (int i = 0; i < nl; i++) total += layer[i].Sn;
        for (int i = 0; i < p.Njob; i++) total += p.Job[i].Out.N;
        if (total >= (long)n + 8) { StoreFrame(content, level, flags, o); return; }
        for (int i = 0; i < nl; i++) if (layer[i].Id >= LAYER_SPLIT) flags |= layer[i].Id == LAYER_ARM64 ? F_CODE : F_LAYERS;
        for (int i = 0; i < p.Nseg; i++) if (p.Kind[i] == SEG_GEN && p.Par[i] >= PAR_CODE) flags |= F_CODE;
        o.Need(total + HEADER_MAX);
        PutHeader(o, level, flags | text, n, total, (PlanMemory(p, n, layer[..nl], scratch) + (1 << 20) - 1) >> 20);
        o.Put(b.Span);
        for (int i = 0; i < nl; i++) o.Put(layer[i].Side.AsSpan(0, layer[i].Sn));
        for (int i = 0; i < p.Njob; i++) o.Put(p.Job[i].Out.Span);
        foreach (int i in p.List[SEG_RAW]) o.Put(cur.AsSpan((int)((long)i * SEG), p.SegLen(i)));
        o.Le64(Xxh64(content));
    }

    // ---------- decompression ----------
    /// <summary>b[0, h.Body): what follows the header h. Writes all of dst, which has h.Content bytes.</summary>
    public static void Decompress(Env e, byte[] b, in Header h, ArraySegment<byte> dst)
    {
        int body = (int)h.Body;
        try
        {
            if (body < 8) Env.Corrupt();
            DecompressBody(e, b, body - 8, h, dst);
        }
        catch (Exception x) when (x is IndexOutOfRangeException or ArgumentException or ArithmeticException or NullReferenceException)
        {
            /* must not happen; if it does nevertheless, it is damaged data that nobody thought of */
            throw new ScheatException(ScheatErrorCode.Corrupt, x);
        }
        if (Xxh64(dst) != System.Buffers.Binary.BinaryPrimitives.ReadUInt64LittleEndian(b.AsSpan(body - 8, 8))) Env.Fail(ScheatErrorCode.Checksum);
    }
    private static void DecompressBody(Env e, byte[] b, int n, in Header h, ArraySegment<byte> dst)
    {
        int content = dst.Count;
        if ((h.Flags & F_STORED) != 0)
        {
            if (n != content) Env.Corrupt();
            b.AsSpan(0, n).CopyTo(dst);
            return;
        }
        Rd r = new(b, 0, n);
        ulong nl = r.Varint();
        if (nl > MAX_LAYERS) Env.Corrupt();
        Layer[] layer = new Layer[nl];
        ulong cap = (ulong)Math.Min(T_MAX, content * 64L + (64 << 20) + SEG);
        for (int i = 0; i < layer.Length; i++)
        {
            uint id = r.U8();
            ulong org = r.Varint(), sn = r.Varint();
            int need = id == LAYER_ARM64 ? F_CODE : id > LAYER_DEDUP ? F_LAYERS : 0;
            if (id < LAYER_RECOMPRESS || id > LAYER_ARM64 || (h.Flags & need) != need) Env.Corrupt();
            if (org > cap || sn > (ulong)n || (i == 0 && org != (ulong)content)) Env.Corrupt();
            layer[i] = new Layer((int)id, (long)org, b, 0, (int)sn);
        }
        ulong tn = r.Varint();
        if (tn > cap || (nl == 0 && tn != (ulong)content)) Env.Corrupt();

        Plan p = new() { In = b, N = (long)tn, Nseg = (int)((tn + SEG - 1) / SEG) };
        p.Kind = new byte[p.Nseg];
        p.Par = new uint[p.Nseg];
        for (int i = 0; i < p.Nseg;)
        {
            ulong v = r.Varint(), cnt = (v >> 3) + 1, par = 0;
            int kind = (int)(v & 7);
            if (kind >= SEG_KINDS || cnt > (ulong)(p.Nseg - i) || (kind == SEG_TEXT && (h.Flags & F_TEXT) == 0)) Env.Corrupt();
            if (kind < SEG_RAW)
            {
                par = r.Varint();
                if (par >> 32 != 0) Env.Corrupt();
                if (kind == SEG_GEN && par >= PAR_CODE) { if ((h.Flags & F_CODE) == 0 || par - PAR_CODE is not (< 2 or (>= 4 and < 8))) Env.Corrupt(); }
                else if (kind == SEG_GEN ? par >> 14 != 0 && (par & 16383) < 32 : !Sig.ParOk(kind, (uint)par)) Env.Corrupt();
            }
            for (ulong k = 0; k < cnt; k++, i++)
            {
                p.Kind[i] = (byte)kind;
                p.Par[i] = k != 0 ? NextPar(kind, p.Par[i - 1]) : (uint)par;
            }
        }
        ListSegments(p);
        int gen = p.Cnt(SEG_GEN);
        if (gen != 0)
        {
            uint v = r.U8();
            p.Codec = (int)(v >> 5);
            p.TabBits = (int)(v & 31);
            ulong w = r.Varint();
            if (p.Codec == CODEC_SKIP || (p.Codec > CODEC_SKIP && (h.Flags & F_TEXT) == 0) || p.TabBits > TAB_BITS_MAX || (p.Codec != CODEC_LZ && p.TabBits < 10) || w > (ulong)gen || (p.Codec == CODEC_LZ && w != 0)) Env.Corrupt();
            p.Warm = (int)w;
        }
        for (int k = 0; k < SEG_KINDS; k++)
        {
            if (k == SEG_RAW || p.Cnt(k) == 0) continue;
            ulong g = r.Varint();
            if (g == 0 || g > MAX_GROUPS || (int)g + (k != 0 ? 0 : p.Warm) > p.Cnt(k) || (k == SEG_TEXT && p.Cnt(k) > (int)g * Bwt.BLOCK)) Env.Corrupt();
            p.Groups[k] = (int)g;
        }
        int first = MakeJobs(p);
        /* the header must not understate the memory: callers rely on it for their limit */
        if ((PlanMemory(p, content, layer, 0) + (1 << 20) - 1) >> 20 > h.Memory) Env.Corrupt();
        for (int i = 0; i < p.Njob; i++)
        {
            ulong l = r.Varint();
            if (l > (ulong)n) Env.Corrupt();
            p.Job[i].InN = (int)l;
        }
        for (int i = 0; i < layer.Length; i++) layer[i] = layer[i] with { At = r.Bytes((ulong)layer[i].Sn) };
        for (int i = 0; i < p.Njob; i++) p.Job[i].In = r.Bytes((ulong)p.Job[i].InN);
        if (p.Bytes[SEG_RAW] != r.Left) Env.Corrupt();
        ArraySegment<byte> t = nl != 0 ? Alloc(p.N) : dst;
        p.T = t;
        foreach (int i in p.List[SEG_RAW])
        {
            int l = p.SegLen(i);
            b.AsSpan(r.Bytes((ulong)l), l).CopyTo(t.AsSpan((int)((long)i * SEG)));
        }
        RunJobs(e, p, first);

        for (int i = layer.Length; i-- > 0;)
        {
            Layer l = layer[i];
            long scratch = (h.Memory << 20) - content - LayerMemory(layer, i, p.N); /* not negative: see above */
            if (l.Id == LAYER_BRANCH)
            {
                if (l.Org != t.Count) Env.Corrupt();
                Branch.Inverse(t, new Rd(b, l.At, l.Sn));
                if (i == 0) t.AsSpan().CopyTo(dst);
                continue;
            }
            ArraySegment<byte> o = i != 0 ? Alloc(l.Org) : dst;
            if (l.Id is LAYER_DEDUP or LAYER_COPIES) Dedup.Inverse(l.Id, t, b, l.At, l.Sn, o);
            else if (l.Id == LAYER_SPLIT) Split.Inverse(t, b, l.At, l.Sn, o);
            else if (l.Id == LAYER_ARM64) Arm64.Inverse(t, b, l.At, l.Sn, o);
            else Recompress.Inverse(e, t, b, l.At, l.Sn, o, scratch);
            t = o;
        }

        static ArraySegment<byte> Alloc(long n)
        {
            if (n > Array.MaxLength) Env.Fail(ScheatErrorCode.OutOfMemory);
            return GC.AllocateUninitializedArray<byte>((int)n);
        }
    }
}
