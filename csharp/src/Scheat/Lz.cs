// LZ77 with context-coded tokens, in the tradition of LZMA: repeated distances, a 12-state history
// of token types, literals predicted from their context (lz.c).
// Copyright (c) 2026 Taiizor. MIT License.
using System;
using System.Runtime.CompilerServices;
using static Scheat.Common;

namespace Scheat;

/// <summary>Dictionary coder for the fast levels.</summary>
internal static unsafe class Lz
{
    private const int LEN_MIN = 2, LEN_MAX = 273, LEN_COUNT = LEN_MAX - LEN_MIN + 1;
    private const int PS_MAX = 4;                               /* position classes (alignment) */

    /* The model: one uint per adaptive bit, two 16-bit estimates (fast in the low half). Places of the parts: */
    private const int IS_MATCH = 0;                             /* [12][PS_MAX] */
    private const int IS_REP = IS_MATCH + 12 * PS_MAX;          /* [12] */
    private const int IS_REP0 = IS_REP + 12;                    /* [12] */
    private const int IS_REP0_LONG = IS_REP0 + 12;              /* [12][PS_MAX] */
    private const int IS_REP1 = IS_REP0_LONG + 12 * PS_MAX;     /* [12] */
    private const int IS_REP2 = IS_REP1 + 12;                   /* [12] */
    private const int LEN = IS_REP2 + 12;                       /* a length model */
    private const int REP_LEN = LEN + LEN_SIZE;                 /* a length model */
    private const int SLOT = REP_LEN + LEN_SIZE;                /* [4][64] */
    private const int SPEC = SLOT + 4 * 64;                     /* [14][32] */
    private const int ALIGN = SPEC + 14 * 32;                   /* [16] */
    private const int LIT = ALIGN + 16;                         /* [256][256]: order 1 */
    private const int MATCHED = LIT + 256 * 256;                /* [2][8][256]: right after a match */
    private const int SIZE = MATCHED + 2 * 8 * 256;
    /* a length model */
    private const int CHOICE = 0, CHOICE2 = 1, LOW = 2, MID = LOW + PS_MAX * 8, HIGH = MID + PS_MAX * 8, LEN_SIZE = HIGH + 256;

    /// <summary>Rep: distance - 1.</summary>
    private struct Hist { public fixed uint Rep[4]; public int State; }

    /// <summary>sizeof(Lz) of the C implementation: part of the memory figure in the frame header.</summary>
    public const long MEMORY = 284560;                          /* = 4 * SIZE */

    private static Block NewModel()
    {
        Block m = new(SIZE * sizeof(uint), zero: false);
        new Span<uint>(m.P, SIZE).Fill(32768 | 32768u << 16);
        return m;
    }

    /// <summary>A lighter adaptive bit than Prob: speed matters more here.</summary>
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static int Bit<TMode>(Rc c, uint* p, int bit) where TMode : struct, IRcMode
    {
        uint v = *p, a = (ushort)v, b = v >> 16;
        bit = c.BitM<TMode>((a + b) >> 1, bit);                 /* stays well inside 1..65535 */
        if (bit != 0) { a += (65535 - a) >> 4; b += (65535 - b) >> 7; }
        else { a -= a >> 4; b -= b >> 7; }
        *p = a | b << 16;
        return bit;
    }
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static uint Price(uint* p, int bit) => Rc.CostOf(((uint)(ushort)*p + (*p >> 16)) >> 1, bit) >> 8; /* 1/256 bit */

    private static int StateLit(int s) => s < 4 ? 0 : s < 10 ? s - 3 : s - 6;
    private static int StateMatch(int s) => s < 7 ? 7 : 10;
    private static int StateRep(int s) => s < 7 ? 8 : 11;
    private static int StateShort(int s) => s < 7 ? 9 : 11;

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static int Tree<TMode>(Rc c, uint* p, int nbits, int v) where TMode : struct, IRcMode
    {
        int r = 1;
        for (int b = nbits - 1; b >= 0; b--) r = r * 2 + Bit<TMode>(c, p + r, v >> b & 1);
        return r - (1 << nbits);
    }
    private static int CodeLen<TMode>(Rc c, uint* m, int ps, int v) where TMode : struct, IRcMode
    { /* v: length - LEN_MIN */
        if (Bit<TMode>(c, m + CHOICE, v >= 8 ? 1 : 0) == 0) return Tree<TMode>(c, m + LOW + ps * 8, 3, v);
        if (Bit<TMode>(c, m + CHOICE2, v >= 16 ? 1 : 0) == 0) return 8 + Tree<TMode>(c, m + MID + ps * 8, 3, v - 8);
        return 16 + Tree<TMode>(c, m + HIGH, 8, v - 16);
    }
    private static int DistSlot(uint d)
    {                       /* d: distance - 1 */
        if (d < 4) return (int)d;
        int n = Ilog2(d);
        return n * 2 + (int)(d >> (n - 1) & 1);
    }
    private static uint CodeDist<TMode>(Rc c, uint* m, int len, uint d) where TMode : struct, IRcMode
    {
        int ls = len - LEN_MIN < 3 ? len - LEN_MIN : 3;
        int slot = Tree<TMode>(c, m + SLOT + ls * 64, 6, TMode.Mode == Rc.DEC ? 0 : DistSlot(d));
        if (slot < 4) return (uint)slot;
        int extra = (slot >> 1) - 1;
        uint v = (2u | (uint)(slot & 1)) << extra;
        if (slot < 14) return v | (uint)Tree<TMode>(c, m + SPEC + slot * 32, extra, (int)(d & ((1u << extra) - 1)));
        for (int b = extra - 1; b >= 4; b--) v |= (uint)c.BitM<TMode>(32768, (int)(d >> b & 1)) << b;
        return v | (uint)Tree<TMode>(c, m + ALIGN, 4, (int)(d & 15));
    }
    /// <summary>After a match the byte at the old distance (mb) is a strong hint: it did not fit.</summary>
    private static int CodeLit<TMode>(Rc c, uint* m, uint c1, int state, uint mb, int v) where TMode : struct, IRcMode
    {
        int r = 1, b = 7;
        uint* lit = m + LIT + c1 * 256;
        if (state >= 7)
        {
            uint* matched = m + MATCHED + (c1 >> 5) * 256;
            while (b >= 0)
            {
                int hint = (int)(mb >> b & 1), bit = Bit<TMode>(c, matched + hint * 8 * 256 + r, v >> b & 1);
                r = r * 2 + bit;
                b--;
                if (bit != hint) break;
            }
        }
        for (; b >= 0; b--) r = r * 2 + Bit<TMode>(c, lit + r, v >> b & 1);
        return r & 255;
    }

    // ---------- decoder ----------
    public static void Decode(Rc c, byte* s, long n)
    {
        Block mem = NewModel();
        uint* m = (uint*)mem.P;
        uint rep0 = 0, rep1 = 0, rep2 = 0, rep3 = 0, pmask = (uint)c.Bit(32768, 0) * 3;
        int st = 0;
        long pos = 0;
        while (pos < n)
        {
            int ps = (int)((uint)pos & pmask);
            if (Bit<ModeDec>(c, m + IS_MATCH + st * PS_MAX + ps, 0) == 0)
            {
                uint c1 = pos != 0 ? s[pos - 1] : 0u, mb = st >= 7 ? s[pos - rep0 - 1] : 0u;
                s[pos++] = (byte)CodeLit<ModeDec>(c, m, c1, st, mb, 0);
                st = StateLit(st);
                continue;
            }
            int len;
            if (Bit<ModeDec>(c, m + IS_REP + st, 0) == 0)
            {
                len = LEN_MIN + CodeLen<ModeDec>(c, m + LEN, ps, 0);
                uint d = CodeDist<ModeDec>(c, m, len, 0);
                rep3 = rep2; rep2 = rep1; rep1 = rep0; rep0 = d;
                st = StateMatch(st);
            }
            else if (Bit<ModeDec>(c, m + IS_REP0 + st, 0) == 0)
            {
                if (Bit<ModeDec>(c, m + IS_REP0_LONG + st * PS_MAX + ps, 0) == 0) { len = 1; st = StateShort(st); }
                else { len = LEN_MIN + CodeLen<ModeDec>(c, m + REP_LEN, ps, 0); st = StateRep(st); }
            }
            else
            {
                uint d;
                if (Bit<ModeDec>(c, m + IS_REP1 + st, 0) == 0) d = rep1;
                else
                {
                    if (Bit<ModeDec>(c, m + IS_REP2 + st, 0) == 0) d = rep2;
                    else { d = rep3; rep3 = rep2; }
                    rep2 = rep1;
                }
                rep1 = rep0;
                rep0 = d;
                len = LEN_MIN + CodeLen<ModeDec>(c, m + REP_LEN, ps, 0);
                st = StateRep(st);
            }
            long dist = (long)rep0 + 1;
            if (dist > pos || len > n - pos) Env.Corrupt();
            byte* to = s + pos, from = to - dist;
            if (dist >= len) Unsafe.CopyBlockUnaligned(to, from, (uint)len);
            else for (int i = 0; i < len; i++) to[i] = from[i];
            pos += len;
        }
        GC.KeepAlive(mem);
    }

    // ---------- encoder ----------
    /// <summary>Dist: distance - 1.</summary>
    private struct Match { public uint Len, Dist; }

    /// <summary>One step of the cheapest path; Rep: -1 literal, 0..3 repeated distance, 4 new distance.</summary>
    private struct Node { public uint Cost, Prev, Len, Dist; public int Rep; public Hist H; }

    /// <summary>effort: 1..5.</summary>
    public static void Encode(Rc c, byte* s, long n, int effort) => new Enc(c, s, n, effort).Run();

    private sealed class Enc
    {
        private const int H3_BITS = 14, OPT = 4096, PRICE_REFRESH = 2048;

        private readonly record struct Cfg(int Depth, int Nice, int Bits, bool H3, bool Lazy, bool Opt);
        private static readonly Cfg[] Config = [
            new(1, 32, 16, false, false, false), new(1, 32, 16, false, false, false), new(6, 48, 17, true, true, false),
            new(32, 96, 18, true, true, false), new(12, 64, 19, true, false, true), new(48, 200, 20, true, false, true)];

        private readonly Rc _c;
        private readonly Block _model;
        private readonly uint* _m;
        private readonly byte* _s;
        private readonly long _n;
        private readonly uint _pmask;
        private readonly Cfg _cfg;
        private long _pos;
        private Hist _h;
        /* match finder: hash chains (efforts 1-3), binary trees (4-5). The tables hold positions + 1; 0: empty */
        private long _next;                                     /* next position to insert */
        private readonly int _bits;
        private readonly Block _mem4;
        private readonly Block? _mem3, _memChain;
        private readonly uint* _h4, _h3, _chain, _son;           /* _son: two children per position */

        public Enc(Rc c, byte* s, long n, int effort)
        {
            _c = c;
            _model = NewModel();
            _m = (uint*)_model.P;
            _s = s;
            _n = n;
            _cfg = Config[effort];
            long text = 0, step = n / 4096 + 1, seen = 0;
            for (long i = 0; i < n; i += step, seen++) if ((s[i] >= 32 && s[i] < 127) || s[i] == 10 || s[i] == 13 || s[i] == 9) text++;
            _pmask = text * 10 < seen * 8 ? 3u : 0u;            /* binary data is often aligned to 4 bytes */
            _bits = _cfg.Bits;
            while (_bits > 10 && 1L << (_bits - 1) > n) _bits--;
            _mem4 = new Block(4L << _bits);
            _h4 = (uint*)_mem4.P;
            if (_cfg.H3) { _mem3 = new Block(4L << H3_BITS); _h3 = (uint*)_mem3.P; }
            if (_cfg.Opt) { _memChain = new Block(n * 8 + 8, zero: false); _son = (uint*)_memChain.P; }
            else if (_cfg.Depth > 1) { _memChain = new Block(n * 4 + 4, zero: false); _chain = (uint*)_memChain.P; }
        }
        public void Run()
        {
            _c.Bit(32768, _pmask != 0 ? 1 : 0);
            if (_cfg.Opt) ParseOptimal();
            else ParseFast();
            GC.KeepAlive(_model);
            GC.KeepAlive(_mem4);
            GC.KeepAlive(_mem3);
            GC.KeepAlive(_memChain);
        }

        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        private static uint Le32(byte* p)
        {
            uint v = Unsafe.ReadUnaligned<uint>(p);
            return BitConverter.IsLittleEndian ? v : System.Buffers.Binary.BinaryPrimitives.ReverseEndianness(v);
        }
        private void Insert(long to)
        {
            uint* h3 = _h3, h4 = _h4, chain = _chain;
            byte* s = _s;
            int shift = 32 - _bits;
            long next = _next;
            for (; next < to; next++)
            {
                if (next + 4 > _n) { next = to; break; }
                uint v = Le32(s + next), a = v * 0x9E3779B1u >> shift;
                if (chain != null) chain[next] = h4[a];
                h4[a] = (uint)next + 1;
                if (h3 != null) h3[(v << 8) * 0x9E3779B1u >> (32 - H3_BITS)] = (uint)next + 1;
            }
            _next = next;
        }
        /// <summary>One binary tree per hash value, sorted by the bytes that follow the positions. Position i becomes the
        /// root. On the way down the tree is split into the smaller and the larger ones, and the matches found are the most
        /// recent ones of increasing length. If o is null, i is only inserted. Returns the number of matches.</summary>
        private int TreeStep(long i, int best, Match* o, int n)
        {
            long left = _n - i;
            if (left < 4) return n;
            byte* s = _s, t = s + i;
            int max = (int)Math.Min(left, _cfg.Nice), l0 = 0, l1 = 0; /* l0, l1: bytes in common with the neighbours */
            uint v = Le32(t), a = v * 0x9E3779B1u >> (32 - _bits), cur = _h4[a];
            uint* lo = _son + 2 * i, hi = lo + 1;
            _h4[a] = (uint)i + 1;
            if (_h3 != null) _h3[(v << 8) * 0x9E3779B1u >> (32 - H3_BITS)] = (uint)i + 1;
            for (int k = _cfg.Depth; cur != 0 && k > 0; k--)
            {
                byte* b = s + cur - 1;
                uint* pair = _son + 2 * (long)(cur - 1);
                int l = Math.Min(l0, l1);
                l += MatchLen(b + l, t + l, max - l);
                if (o != null && l > best)
                {
                    best = l;
                    o[n].Len = (uint)(l == max ? MatchLen(b, t, (int)Math.Min(left, LEN_MAX)) : l);
                    o[n++].Dist = (uint)i - cur;
                }
                if (l == max) { *lo = pair[0]; *hi = pair[1]; return n; } /* as good as equal: takes its place */
                if (b[l] < t[l]) { *lo = cur; lo = pair + 1; cur = *lo; l0 = l; }
                else { *hi = cur; hi = pair; cur = *hi; l1 = l; }
            }
            *lo = *hi = 0;
            return n;
        }
        /// <summary>All matches at i worth knowing, by increasing length (at most LEN_COUNT). Returns their number. With
        /// trees, it must be called only once per position.</summary>
        private int Find(long i, Match* o)
        {
            if (_son != null) for (; _next < i; _next++) TreeStep(_next, 0, null, 0);
            else Insert(i);
            long left = _n - i;
            if (left < 4) return 0;
            byte* s = _s, here = s + i;
            uint* chain = _chain;
            int max = (int)Math.Min(left, LEN_MAX), best = 2, n = 0, nice = _cfg.Nice;
            uint v = Le32(here), p;
            if (_h3 != null)
            {
                p = _h3[(v << 8) * 0x9E3779B1u >> (32 - H3_BITS)];
                if (p != 0 && i - (p - 1) <= 1 << 16)
                {
                    int l = MatchLen(s + p - 1, here, max);
                    if (l > best) { best = l; o[n].Len = (uint)l; o[n++].Dist = (uint)i - p; }
                }
            }
            if (_son != null) { _next = i + 1; return TreeStep(i, best, o, n); }
            p = _h4[v * 0x9E3779B1u >> (32 - _bits)];
            for (int k = _cfg.Depth; p != 0 && k > 0; k--)
            {
                byte* a = s + p - 1;
                if (best < max && a[best] == here[best])
                {
                    int l = MatchLen(a, here, max);
                    if (l > best)
                    {
                        best = l;
                        o[n].Len = (uint)l;
                        o[n++].Dist = (uint)i - p;
                        if (l >= nice) break;
                    }
                }
                if (chain == null) break;
                p = chain[p - 1];
            }
            return n;
        }

        // ---------- tokens ----------
        private void PutLit()
        {
            byte* s = _s;
            long p = _pos;
            int st = _h.State;
            Bit<ModeEnc>(_c, _m + IS_MATCH + st * PS_MAX + ((uint)p & _pmask), 0);
            CodeLit<ModeEnc>(_c, _m, p != 0 ? s[p - 1] : 0u, st, st >= 7 ? s[p - _h.Rep[0] - 1] : 0u, s[p]);
            _h.State = StateLit(st);
            _pos++;
        }
        /// <summary>r: 0..3 repeated distance, 4: new distance d.</summary>
        private void PutMatch(int r, uint len, uint d)
        {
            Rc c = _c;
            uint* m = _m;
            int st = _h.State, ps = (int)((uint)_pos & _pmask);
            Bit<ModeEnc>(c, m + IS_MATCH + st * PS_MAX + ps, 1);
            Bit<ModeEnc>(c, m + IS_REP + st, r < 4 ? 1 : 0);
            if (r == 4)
            {
                CodeLen<ModeEnc>(c, m + LEN, ps, (int)len - LEN_MIN);
                CodeDist<ModeEnc>(c, m, (int)len, d);
                _h.Rep[3] = _h.Rep[2]; _h.Rep[2] = _h.Rep[1]; _h.Rep[1] = _h.Rep[0]; _h.Rep[0] = d;
                _h.State = StateMatch(st);
            }
            else
            {
                Bit<ModeEnc>(c, m + IS_REP0 + st, r > 0 ? 1 : 0);
                if (r == 0)
                {
                    Bit<ModeEnc>(c, m + IS_REP0_LONG + st * PS_MAX + ps, len > 1 ? 1 : 0);
                    if (len == 1) { _h.State = StateShort(st); _pos++; return; }
                }
                else
                {
                    Bit<ModeEnc>(c, m + IS_REP1 + st, r > 1 ? 1 : 0);
                    if (r > 1) Bit<ModeEnc>(c, m + IS_REP2 + st, r > 2 ? 1 : 0);
                    uint t = _h.Rep[r];
                    for (int i = r; i > 0; i--) _h.Rep[i] = _h.Rep[i - 1];
                    _h.Rep[0] = t;
                }
                CodeLen<ModeEnc>(c, m + REP_LEN, ps, (int)len - LEN_MIN);
                _h.State = StateRep(st);
            }
            _pos += len;
        }

        // ---------- greedy / lazy parsing (efforts 1-3) ----------
        private uint BestRep(long i, ref int r)
        {
            int max = (int)Math.Min(_n - i, LEN_MAX), best = 0;
            for (int k = 0; k < 4; k++)
            {
                long d = (long)_h.Rep[k] + 1;
                if (d > i) continue;
                int l = MatchLen(_s + i - d, _s + i, max);
                if (l >= 2 && l > best) { best = l; r = k; }
            }
            return (uint)best;
        }
        private static bool FarTooShort(uint len, uint d) => (len == 3 && d >= 1u << 12) || (len == 4 && d >= 1u << 19);

        /// <summary>The longest match at i, of length 0 if there is none.</summary>
        private Match Longest(long i, Match* list)
        {
            int k = Find(i, list);
            return k != 0 ? list[k - 1] : default;
        }
        [SkipLocalsInit]
        private void ParseFast()
        {
            Match* list = stackalloc Match[LEN_COUNT];
            Match ahead = default;                              /* the match at `known` */
            long known = -1;
            uint misses = 0;
            while (_pos < _n)
            {
                int r = 0;
                Match m = known == _pos ? ahead : Longest(_pos, list);
                uint rl = BestRep(_pos, ref r), len = m.Len, d = m.Dist;
                if (len != 0 && FarTooShort(len, d)) len = 0;
                if (rl != 0 && (rl + 1 >= len || (rl + 2 >= len && d >= 512) || (rl + 3 >= len && d >= 32768)))
                {
                    PutMatch(r, rl, 0);
                    misses = 0;
                    continue;
                }
                if (len == 0)
                {
                    /* incompressible data: look less and less often */
                    uint run = 1 + (misses++ >> 6);
                    if (run > 16) run = 16;
                    while (run-- != 0 && _pos < _n) PutLit();
                    continue;
                }
                misses = 0;
                if (_cfg.Lazy && len < (uint)_cfg.Nice && _pos + 1 < _n)
                {
                    int r2 = 0;
                    known = _pos + 1;
                    ahead = Longest(known, list);
                    uint rl2 = BestRep(known, ref r2), len2 = ahead.Len, d2 = ahead.Dist;
                    if (rl2 + 1 > len || len2 > len + 1 || (len2 > len && d2 <= d * 2) || (len2 == len && d2 < d >> 7)) { PutLit(); continue; }
                }
                PutMatch(4, len, d);
            }
        }

        // ---------- optimal parsing (efforts 4-5): cheapest path through the next tokens ----------
        /* prices in 1/256 bit; places of the tables: */
        private const int P_LEN = 0;                                    /* [2][PS_MAX][LEN_COUNT] */
        private const int P_SLOT = P_LEN + 2 * PS_MAX * LEN_COUNT;      /* [4][64] */
        private const int P_ALIGN = P_SLOT + 4 * 64;                    /* [16] */
        private const int P_SPEC = P_ALIGN + 16;                        /* [14][32] */
        private const int P_SIZE = P_SPEC + 14 * 32;

        private static uint TreePrice(uint* p, int nbits, int v)
        {
            uint r = 1, t = 0;
            for (int b = nbits - 1; b >= 0; b--) { int bit = v >> b & 1; t += Price(p + r, bit); r = r * 2 + (uint)bit; }
            return t;
        }
        private void FillPrices(uint* p)
        {
            uint* m = _m;
            for (int k = 0; k < 2; k++)
            {
                uint* l = m + (k != 0 ? REP_LEN : LEN), t = p + P_LEN + k * PS_MAX * LEN_COUNT;
                uint c0 = Price(l + CHOICE, 0), c1 = Price(l + CHOICE, 1), c10 = c1 + Price(l + CHOICE2, 0), c11 = c1 + Price(l + CHOICE2, 1);
                for (int ps = 0; ps <= _pmask; ps++)
                {
                    uint* q = t + ps * LEN_COUNT;
                    for (int v = 0; v < 8; v++)
                    {
                        q[v] = c0 + TreePrice(l + LOW + ps * 8, 3, v);
                        q[v + 8] = c10 + TreePrice(l + MID + ps * 8, 3, v);
                    }
                    for (int v = 16; v < LEN_COUNT; v++) q[v] = ps != 0 ? t[v] : c11 + TreePrice(l + HIGH, 8, v - 16);
                }
            }
            for (int k = 0; k < 4; k++) for (int v = 0; v < 64; v++) p[P_SLOT + k * 64 + v] = TreePrice(m + SLOT + k * 64, 6, v) + (v >= 14 ? (uint)((v >> 1) - 5) * 256 : 0);
            for (int v = 0; v < 16; v++) p[P_ALIGN + v] = TreePrice(m + ALIGN, 4, v);
            for (int k = 4; k < 14; k++) for (int v = 0; v < 1 << ((k >> 1) - 1); v++) p[P_SPEC + k * 32 + v] = TreePrice(m + SPEC + k * 32, (k >> 1) - 1, v);
        }
        private uint LitPrice(long i, Hist* h)
        {
            byte* s = _s;
            uint c1 = i != 0 ? s[i - 1] : 0u, r = 1, t = 0;
            uint* lit = _m + LIT + c1 * 256;
            int v = s[i], b = 7;
            if (h->State >= 7)
            {
                uint* matched = _m + MATCHED + (c1 >> 5) * 256;
                int mb = s[i - h->Rep[0] - 1];
                while (b >= 0)
                {
                    int bit = v >> b & 1, hint = mb >> b & 1;
                    t += Price(matched + hint * 8 * 256 + r, bit);
                    r = r * 2 + (uint)bit;
                    b--;
                    if (bit != hint) break;
                }
            }
            for (; b >= 0; b--)
            {
                int bit = v >> b & 1;
                t += Price(lit + r, bit);
                r = r * 2 + (uint)bit;
            }
            return t;
        }
        private static uint DistPrice(uint* p, uint len, uint d)
        {
            int ls = len - LEN_MIN < 3 ? (int)(len - LEN_MIN) : 3, slot = DistSlot(d);
            uint t = p[P_SLOT + ls * 64 + slot];
            if (slot >= 14) t += p[P_ALIGN + (d & 15)];
            else if (slot >= 4) t += p[P_SPEC + slot * 32 + (d & ((1u << ((slot >> 1) - 1)) - 1))];
            return t;
        }
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        private static void Relax(Node* o, uint from, uint to, uint cost, uint len, uint dist, int rep, ref uint last)
        {
            while (last < to) o[++last].Cost = ~0u;
            Node* q = o + to;
            if (cost < q->Cost) { q->Cost = cost; q->Prev = from; q->Len = len; q->Dist = dist; q->Rep = rep; }
        }
        /// <summary>History after the best way to get to q.</summary>
        private static void Arrive(Node* q, Node* f)
        {
            Hist h = f->H;
            int st = h.State;
            if (q->Rep < 0) h.State = StateLit(st);
            else if (q->Rep == 4)
            {
                h.Rep[3] = h.Rep[2]; h.Rep[2] = h.Rep[1]; h.Rep[1] = h.Rep[0]; h.Rep[0] = q->Dist;
                h.State = StateMatch(st);
            }
            else if (q->Len == 1) h.State = StateShort(st);
            else
            {
                uint t = h.Rep[q->Rep];
                for (int i = q->Rep; i > 0; i--) h.Rep[i] = h.Rep[i - 1];
                h.Rep[0] = t;
                h.State = StateRep(st);
            }
            q->H = h;
        }

        [SkipLocalsInit]
        private void ParseOptimal()
        {
            Block mo = new((OPT + LEN_MAX + 1) * (long)sizeof(Node), zero: false), mp = new(P_SIZE * sizeof(uint)), mt = new((OPT + LEN_MAX + 1) * sizeof(uint));
            Node* o = (Node*)mo.P;
            uint* pr = (uint*)mp.P, path = (uint*)mt.P, z = _m;
            Match* m = stackalloc Match[LEN_COUNT];
            byte* s = _s;
            long refresh = 0, n = _n;
            uint nice = (uint)_cfg.Nice;
            while (_pos < n)
            {
                if (_pos >= refresh) { FillPrices(pr); refresh = _pos + PRICE_REFRESH; }
                long start = _pos;
                uint last = 0, cur = 0;
                o[0].Cost = 0;
                o[0].H = _h;
                for (; ; cur++)
                {
                    Node* q = o + cur;
                    if (cur != 0) Arrive(q, o + q->Prev);
                    long i = start + cur;
                    if ((cur != 0 && cur == last && cur >= 64) || cur >= OPT || i >= n) break;
                    int st = q->H.State, ps = (int)((uint)i & _pmask), k = Find(i, m);

                    if (k != 0 && m[k - 1].Len >= nice)
                    { /* long match: take it and stop looking */
                        Relax(o, cur, cur + m[k - 1].Len, 0, m[k - 1].Len, m[k - 1].Dist, 4, ref last);
                        cur += m[k - 1].Len;
                        break;
                    }
                    int left = (int)Math.Min(n - i, LEN_MAX);
                    uint* isMatch = z + IS_MATCH + st * PS_MAX + ps, isLong = z + IS_REP0_LONG + st * PS_MAX + ps;
                    uint pm = q->Cost + Price(isMatch, 1), prep = pm + Price(z + IS_REP + st, 1), pnew = pm + Price(z + IS_REP + st, 0);
                    Relax(o, cur, cur + 1, q->Cost + Price(isMatch, 0) + LitPrice(i, &q->H), 1, 0, -1, ref last);
                    bool found = false;
                    for (int r = 0; r < 4; r++)
                    {
                        long d = (long)q->H.Rep[r] + 1;
                        if (d > i || s[i - d] != s[i]) continue;
                        uint p = prep + Price(z + IS_REP0 + st, r > 0 ? 1 : 0);
                        if (r == 0)
                        {
                            Relax(o, cur, cur + 1, p + Price(isLong, 0), 1, 0, 0, ref last);
                            p += Price(isLong, 1);
                        }
                        else
                        {
                            p += Price(z + IS_REP1 + st, r > 1 ? 1 : 0);
                            if (r > 1) p += Price(z + IS_REP2 + st, r > 2 ? 1 : 0);
                        }
                        uint l = (uint)MatchLen(s + i - d, s + i, left);
                        if (l >= nice)
                        { /* long enough: take it and stop looking */
                            Relax(o, cur, cur + l, 0, l, 0, r, ref last);
                            cur += l;
                            found = true;
                            break;
                        }
                        uint* pl = pr + P_LEN + (PS_MAX + ps) * LEN_COUNT;
                        for (uint j = 2; j <= l; j++) Relax(o, cur, cur + j, p + pl[j - LEN_MIN], j, 0, r, ref last);
                    }
                    if (found) break;
                    uint* pn = pr + P_LEN + ps * LEN_COUNT;
                    uint t = 3;
                    for (int a = 0; a < k; a++)
                        for (; t <= m[a].Len; t++) Relax(o, cur, cur + t, pnew + pn[t - LEN_MIN] + DistPrice(pr, t, m[a].Dist), t, m[a].Dist, 4, ref last);
                }
                int np = 0;
                for (uint t = cur; t != 0; t = o[t].Prev) path[np++] = t;
                while (np-- > 0)
                {
                    Node* q = o + path[np];
                    if (q->Rep < 0) PutLit();
                    else PutMatch(q->Rep, q->Len, q->Dist);
                }
            }
            GC.KeepAlive(mo);
            GC.KeepAlive(mp);
            GC.KeepAlive(mt);
        }
    }
}
