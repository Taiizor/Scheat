// JPEG: entropy decoding, coefficient model, exact re-encoding (jpeg.c). Baseline, extended and
// progressive Huffman JPEGs with 8 bits per sample are supported.
// The coefficient model builds on ideas from PackJPG and Lepton: neighbouring blocks predict
// magnitudes, and pixels should continue across block edges.
// Copyright (c) 2026 Taiizor. MIT License.
using System;
using System.Runtime.CompilerServices;
using static Scheat.Common;

namespace Scheat;

/// <summary>Lossless JPEG recompression: undo the Huffman coding, model the DCT coefficients, and rebuild the
/// file bit for bit.</summary>
internal sealed unsafe class Jpeg
{
    /// <summary>zigzag -> natural order (row * 8 + column)</summary>
    private static ReadOnlySpan<byte> ZZ => [
        0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
        35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63];
    private const int MAX_SCANS = 200;

    private sealed class Huff
    {
        public readonly byte[] Bits = new byte[17], Val = new byte[256], Size = new byte[256];
        public readonly ushort[] Code = new ushort[256];
        public readonly int[] Maxcode = new int[18], Delta = new int[17];
        public bool Ok;

        public bool Build()
        {
            int k = 0, code = 0;
            Array.Clear(Size);
            for (int l = 1; l <= 16; l++)
            {
                Delta[l] = k - code;
                for (int i = 0; i < Bits[l]; i++, k++, code++)
                {
                    if (Size[Val[k]] != 0) return false;    /* a symbol with two codes could not be rebuilt */
                    Code[Val[k]] = (ushort)code;
                    Size[Val[k]] = (byte)l;
                }
                Maxcode[l] = Bits[l] != 0 ? code - 1 : -1;
                if (code > 1 << l) return false;
                code <<= 1;
            }
            Ok = true;
            return true;
        }
    }
    /// <summary>Bw x Bh blocks stored, Rw x Rh real.</summary>
    private struct Comp { public int Id, H, V, Tq; public uint Bw, Bh, Rw, Rh; public short[] Coef; }
    private sealed class Scan
    {
        public int N, Ss, Se, Ah, Al;
        public readonly int[] Ci = new int[4], Td = new int[4], Ta = new int[4];
    }

    /// <summary>Fill bit before markers.</summary>
    public int Pad { get; private set; }
    /// <summary>Memory for the coefficients.</summary>
    public long CoefBytes { get; private set; }
    private readonly long _maxCoef;
    private int _nc, _hmax, _vmax;
    private bool _prog;
    private uint _w, _h, _mcux, _mcuy, _ri;
    private readonly Comp[] _c = new Comp[4];
    private readonly ushort[][] _q = [new ushort[64], new ushort[64], new ushort[64], new ushort[64]]; /* natural order */
    private readonly Huff[] _dc = [new(), new(), new(), new()], _ac = [new(), new(), new(), new()];

    private Jpeg(long maxCoef) => _maxCoef = maxCoef;

    // ---------- entropy coded segments ----------
    private ref struct JR(ReadOnlySpan<byte> b, int pos, int pad)
    {
        private readonly ReadOnlySpan<byte> _b = b;
        public int Pos = pos, Bad, Pad = pad;               /* Pad: -1: not seen yet */
        private uint _acc;
        private int _cnt;

        private void Fill()
        {
            while (_cnt <= 24)
            {
                uint v = 0;
                if (Pos < _b.Length)
                {
                    if (_b[Pos] != 0xff) v = _b[Pos++];
                    else if (Pos + 1 < _b.Length && _b[Pos + 1] == 0) { v = 0xff; Pos += 2; }
                    else { Bad++; if (Bad > 16) return; }   /* a marker: feed zeros, notice later */
                }
                else { Bad++; if (Bad > 16) return; }
                _acc |= v << (24 - _cnt);
                _cnt += 8;
            }
        }
        public uint Get(int k)
        {
            if (k == 0) return 0;
            if (_cnt < k) Fill();
            uint v = _acc >> (32 - k);
            _acc <<= k;
            _cnt -= k;
            if (_cnt < 0) { _cnt = 0; Bad = 99; }
            return v;
        }
        public int Huff(Huff h)
        {
            if (_cnt < 16) Fill();
            int[] maxcode = h.Maxcode;
            for (int l = 1; l <= 16; l++)
            {
                int code = (int)(_acc >> (32 - l));
                if (code <= maxcode[l])
                {
                    _acc <<= l;
                    _cnt -= l;
                    if (_cnt < 0) { Bad = 99; _cnt = 0; }
                    return h.Val[(code + h.Delta[l]) & 255];
                }
            }
            Bad = 99;
            return 0;
        }
        /// <summary>Leaves the entropy coded data: the unread bits must be padding. False on trouble.</summary>
        public bool Align()
        {
            int over = Bad > 16 ? 99 : Bad;                 /* bytes invented by Fill */
            int left = _cnt - over * 8;
            if (left < 0) return false;
            while (left >= 8)
            {                              /* give back whole bytes */
                Pos -= Pos >= 2 && _b[Pos - 1] == 0 && _b[Pos - 2] == 0xff ? 2 : 1;
                left -= 8;
            }
            if (left != 0)
            {
                uint v = _acc >> (32 - left), ones = (1u << left) - 1;
                if (v != 0 && v != ones) return false;
                int p = v != 0 ? 1 : 0;
                if (Pad >= 0 && Pad != p) return false;
                Pad = p;
            }
            _acc = 0;
            _cnt = Bad = 0;
            return true;
        }
        /// <summary>Skips the marker RSTn, if it is there.</summary>
        public bool Restart(int rst)
        {
            if (Pos + 2L > _b.Length || _b[Pos] != 0xff || _b[Pos + 1] != 0xd0 + rst) return false;
            Pos += 2;
            return true;
        }
    }
    private sealed class JW(Buf o)
    {
        public readonly Buf Out = o;
        private ulong _acc;
        private int _cnt;

        public void Put(uint v, int k)
        {
            _acc = _acc << k | (v & (uint)((1ul << k) - 1));
            _cnt += k;
            while (_cnt >= 8)
            {
                uint x = (uint)(_acc >> (_cnt - 8)) & 255;
                Out.U8(x);
                if (x == 255) Out.U8(0);
                _cnt -= 8;
            }
        }
        public void Align(int pad) { if (_cnt != 0) Put(pad != 0 ? 255u : 0, 8 - _cnt); }
    }

    private static int Extend(uint v, int s) => s != 0 && v < 1u << (s - 1) ? (int)v - (1 << s) + 1 : (int)v;
    private static int Bitlen(uint v) => v != 0 ? Ilog2(v) + 1 : 0;

    /// <summary>One pass over a scan, either reading (JR) or writing (JW) entropy coded data.</summary>
    private sealed class Pass(Jpeg j, Scan s, JW? w)
    {
        private readonly Jpeg _j = j;
        private readonly Scan _s = s;
        private readonly JW? _w = w;                        /* null: reading */
        private readonly int[] _pred = new int[4];
        private uint _eobrun, _nbits;                       /* writing: pending end-of-band run, correction bits */
        private readonly byte[] _corr = new byte[1100];

        private void PutSym(Huff h, int sym)
        {
            if (h.Size[sym] == 0) Env.Corrupt();
            _w!.Put(h.Code[sym], h.Size[sym]);
        }
        private bool ReadDc(ref JR r, int k, Span<short> b)
        {
            if (_s.Ah != 0) { if (r.Get(1) != 0) b[0] |= (short)(1 << _s.Al); return true; }
            int t = r.Huff(_j._dc[_s.Td[k]]);
            if (t > 15) return false;
            _pred[k] += Extend(r.Get(t), t);
            long v = (long)_pred[k] * (1 << _s.Al);
            if (v > 32767 || v < -32768) return false;
            b[0] = (short)v;
            return true;
        }
        private void WriteDc(int k, Span<short> b)
        {
            int v = b[0] >> _s.Al;                          /* arithmetic shift */
            if (_s.Ah != 0) { _w!.Put((uint)v & 1, 1); return; }
            int d = v - _pred[k];
            _pred[k] = v;
            int t = Bitlen(Mag(d));
            if (t > 16) Env.Corrupt();
            PutSym(_j._dc[_s.Td[k]], t);
            if (t != 0) _w!.Put((uint)(d < 0 ? d - 1 : d), t);
        }
        /// <summary>Sequential, or first pass of a band.</summary>
        private bool ReadAc(ref JR r, Huff h, Span<short> b)
        {
            if (_eobrun != 0) { _eobrun--; return true; }
            for (int k = _s.Ss != 0 ? _s.Ss : 1; k <= _s.Se; k++)
            {
                int rs = r.Huff(h), run = rs >> 4, z = rs & 15;
                if (z == 0)
                {
                    if (run == 15) { k += 15; continue; }
                    if (run != 0 && !_j._prog) return false;
                    _eobrun = (1u << run) - 1 + r.Get(run);
                    break;
                }
                k += run;
                if (k > _s.Se) return false;
                long v = (long)Extend(r.Get(z), z) * (1 << _s.Al);
                if (v > 32767 || v < -32767) return false;
                b[ZZ[k]] = (short)v;
            }
            return true;
        }
        private void FlushEob(Huff h)
        {
            if (_eobrun != 0)
            {
                int n = Bitlen(_eobrun) - 1;
                PutSym(h, n << 4);
                if (n != 0) _w!.Put(_eobrun, n);
                _eobrun = 0;
            }
            for (uint i = 0; i < _nbits; i++) _w!.Put(_corr[i], 1);
            _nbits = 0;
        }
        private void WriteAc(Huff h, Span<short> b)
        {
            int run = 0;
            for (int k = _s.Ss != 0 ? _s.Ss : 1; k <= _s.Se; k++)
            {
                int v = b[ZZ[k]];
                uint m = Mag(v) >> _s.Al;
                if (m == 0) { run++; continue; }
                if (_j._prog) FlushEob(h);
                for (; run > 15; run -= 16) PutSym(h, 0xf0);
                int t = Bitlen(m);
                PutSym(h, run << 4 | (t & 15));
                _w!.Put(v < 0 ? ~m : m, t);
                run = 0;
            }
            if (run == 0) return;
            if (!_j._prog) PutSym(h, 0);
            else if (++_eobrun == 0x7fff) FlushEob(h);
        }
        private static void Correct(ref JR r, ref short q, short p1)
        {
            if (r.Get(1) != 0 && ((q < 0 ? -q : q) & p1) == 0) q = (short)(q + (q >= 0 ? p1 : -p1));
        }
        private bool ReadRefine(ref JR r, Huff h, Span<short> b)
        {
            short p1 = (short)(1 << _s.Al);
            int k = _s.Ss;
            if (_eobrun == 0)
            {
                for (; k <= _s.Se; k++)
                {
                    int rs = r.Huff(h), run = rs >> 4, z = rs & 15;
                    short v = 0;
                    if (z != 0)
                    {
                        if (z != 1) return false;
                        v = r.Get(1) != 0 ? p1 : (short)-p1;
                    }
                    else if (run != 15) { _eobrun = (1u << run) + r.Get(run); break; }
                    for (; k <= _s.Se; k++)
                    {
                        ref short x = ref b[ZZ[k]];
                        if (x != 0) Correct(ref r, ref x, p1);
                        else if (--run < 0) break;
                    }
                    if (z != 0) { if (k > _s.Se) return false; b[ZZ[k]] = v; }
                    if (r.Bad > 16) return false;
                }
            }
            if (_eobrun != 0)
            {
                for (; k <= _s.Se; k++) if (b[ZZ[k]] != 0) Correct(ref r, ref b[ZZ[k]], p1);
                _eobrun--;
            }
            return true;
        }
        private void WriteRefine(Huff h, Span<short> b)
        {
            int run = 0, last = 0, nb = 0;
            Span<byte> own = stackalloc byte[64];
            for (int k = _s.Ss; k <= _s.Se; k++) if (Mag(b[ZZ[k]]) >> _s.Al == 1) last = k;
            for (int k = _s.Ss; k <= _s.Se; k++)
            {
                int v = b[ZZ[k]];
                uint m = Mag(v) >> _s.Al;
                if (m == 0) { run++; continue; }
                while (run > 15 && k <= last)
                {
                    FlushEob(h);
                    PutSym(h, 0xf0);
                    run -= 16;
                    for (int i = 0; i < nb; i++) _w!.Put(own[i], 1);
                    nb = 0;
                }
                if (m > 1) { own[nb++] = (byte)(m & 1); continue; }
                FlushEob(h);
                PutSym(h, run << 4 | 1);
                _w!.Put(v < 0 ? 0u : 1, 1);
                for (int i = 0; i < nb; i++) _w!.Put(own[i], 1);
                nb = 0;
                run = 0;
            }
            if (run != 0 || nb != 0)
            {
                own[..nb].CopyTo(_corr.AsSpan((int)_nbits));
                _nbits += (uint)nb;
                if (++_eobrun == 0x7fff || _nbits > 937) FlushEob(h); /* limits of libjpeg */
            }
        }
        private bool DoBlock(ref JR r, int k, short[] coef, long at)
        {
            Span<short> b = coef.AsSpan((int)(at * 64), 64);
            Huff h = _j._ac[_s.Ta[k]];
            if (_w == null)
            {
                if (_s.Ss == 0 && !ReadDc(ref r, k, b)) return false;
                if (_s.Se != 0 && !(_s.Ah != 0 ? ReadRefine(ref r, h, b) : ReadAc(ref r, h, b))) return false;
                return r.Bad <= 16;
            }
            if (_s.Ss == 0) WriteDc(k, b);
            if (_s.Se != 0) { if (_s.Ah != 0) WriteRefine(h, b); else WriteAc(h, b); }
            return true;
        }
        /// <summary>Called before every MCU.</summary>
        private bool Restart(ref JR r, ref uint left, ref int rst)
        {
            uint ri = _j._ri;
            if (ri == 0 || left-- != 0) return true;
            left = ri - 1;
            if (_w == null)
            {
                if (_eobrun != 0 || !r.Align() || !r.Restart(rst)) return false;
            }
            else
            {
                if (_s.Se != 0) FlushEob(_j._ac[_s.Ta[0]]);
                _w.Align(_j.Pad);
                _w.Out.U8(0xff);
                _w.Out.U8(0xd0u + (uint)rst);
            }
            rst = (rst + 1) & 7;
            _eobrun = 0;
            Array.Clear(_pred);
            return true;
        }
        public bool Run(ref JR r)
        {
            Jpeg j = _j;
            uint left = j._ri;
            int rst = 0;
            bool ok = true;
            if (_s.N == 1)
            {
                Comp c = j._c[_s.Ci[0]];
                for (uint y = 0; ok && y < c.Rh; y++)
                    for (uint x = 0; ok && x < c.Rw; x++)
                        ok = Restart(ref r, ref left, ref rst) && DoBlock(ref r, 0, c.Coef, (long)y * c.Bw + x);
            }
            else
            {
                for (uint my = 0; ok && my < j._mcuy; my++)
                    for (uint mx = 0; ok && mx < j._mcux; mx++)
                    {
                        ok = Restart(ref r, ref left, ref rst);
                        for (int k = 0; ok && k < _s.N; k++)
                        {
                            ref Comp c = ref j._c[_s.Ci[k]];
                            for (uint v = 0; ok && v < (uint)c.V; v++)
                                for (uint h = 0; ok && h < (uint)c.H; h++)
                                    ok = DoBlock(ref r, k, c.Coef, (long)(my * (uint)c.V + v) * c.Bw + mx * (uint)c.H + h);
                        }
                    }
            }
            if (ok)
            {
                if (_w == null) ok = _eobrun == 0 && r.Align();
                else { if (_s.Se != 0) FlushEob(j._ac[_s.Ta[0]]); _w.Align(j.Pad); }
            }
            return ok;
        }
    }

    // ---------- markers ----------
    /// <summary>Handles one marker segment (b: after its length). Returns 0: unsupported, 1: fine, 2: a scan starts
    /// (described in s). org: size of the original file.</summary>
    private int Segment(int marker, ReadOnlySpan<byte> b, Scan s, long org)
    {
        int n = b.Length;
        if (marker == 0xdb)
        {
            for (int i = 0; i < n;)
            {
                int t = b[i] & 15, wide = b[i] >> 4;
                i++;
                if (t > 3 || wide > 1 || i + (wide != 0 ? 128 : 64) > n) return 0;
                for (int k = 0; k < 64; k++, i += wide + 1) _q[t][ZZ[k]] = (ushort)(wide != 0 ? Be16(b, i) : b[i]);
            }
            return 1;
        }
        if (marker == 0xc4)
        {
            for (int i = 0; i < n;)
            {
                int t = b[i] & 15, cls = b[i] >> 4, total = 0;
                if (t > 3 || cls > 1 || i + 17 > n) return 0;
                Huff h = cls != 0 ? _ac[t] : _dc[t];
                h.Bits[0] = 0;
                for (int l = 1; l <= 16; l++) total += h.Bits[l] = b[i + l];
                i += 17;
                if (total > 256 || i + total > n) return 0;
                Array.Clear(h.Val);
                b.Slice(i, total).CopyTo(h.Val);
                i += total;
                if (!h.Build()) return 0;
            }
            return 1;
        }
        if (marker == 0xdd) { if (n != 2) return 0; _ri = Be16(b, 0); return 1; }
        if (marker >= 0xc0 && marker <= 0xc2)
        {
            if (_nc != 0 || n < 6 || b[0] != 8) return 0;
            _prog = marker == 0xc2;
            _h = Be16(b, 1);
            _w = Be16(b, 3);
            int nc = b[5];
            if (_w == 0 || _h == 0 || nc < 1 || nc > 4 || n != 6 + 3 * nc) return 0;
            ulong blocks = 0;
            _hmax = _vmax = 1;
            for (int i = 0; i < nc; i++)
            {
                ref Comp c = ref _c[i];
                c.Id = b[6 + 3 * i];
                c.H = b[7 + 3 * i] >> 4;
                c.V = b[7 + 3 * i] & 15;
                c.Tq = b[8 + 3 * i];
                if (c.H < 1 || c.H > 4 || c.V < 1 || c.V > 4 || c.Tq > 3) return 0;
                if (c.H > _hmax) _hmax = c.H;
                if (c.V > _vmax) _vmax = c.V;
            }
            uint mw = 8u * (uint)_hmax, mh = 8u * (uint)_vmax;
            _mcux = (_w + mw - 1) / mw;
            _mcuy = (_h + mh - 1) / mh;
            for (int i = 0; i < nc; i++)
            {
                ref Comp c = ref _c[i];
                c.Bw = _mcux * (uint)c.H;
                c.Bh = _mcuy * (uint)c.V;
                c.Rw = ((_w * (uint)c.H + (uint)_hmax - 1) / (uint)_hmax + 7) / 8;
                c.Rh = ((_h * (uint)c.V + (uint)_vmax - 1) / (uint)_vmax + 7) / 8;
                blocks += (ulong)c.Bw * c.Bh;
            }
            /* fewer than two bits per block are not plausible; this bounds the decoder's memory and time */
            if (blocks * 128 > (ulong)org * 512 + (1u << 20) || blocks * 128 > (ulong)_maxCoef) return 0;
            CoefBytes = (long)blocks * 128;
            for (int i = 0; i < nc; i++)
            {
                long coefs = (long)_c[i].Bw * _c[i].Bh * 64;
                if (coefs > Array.MaxLength) Env.Fail(ScheatErrorCode.OutOfMemory);
                _c[i].Coef = new short[coefs];
            }
            _nc = nc;
            return 1;
        }
        if (marker == 0xda)
        {
            if (_nc == 0 || n < 6 || b[0] < 1 || b[0] > 4 || n != 4 + 2 * b[0]) return 0;
            s.N = b[0];
            int units = 0;
            for (int i = 0; i < s.N; i++)
            {
                int k = 0;
                while (k < _nc && _c[k].Id != b[1 + 2 * i]) k++;
                if (k == _nc) return 0;
                for (int m = 0; m < i; m++) if (s.Ci[m] == k) return 0;
                s.Ci[i] = k;
                s.Td[i] = b[2 + 2 * i] >> 4;
                s.Ta[i] = b[2 + 2 * i] & 15;
                if (s.Td[i] > 3 || s.Ta[i] > 3) return 0;
                units += _c[k].H * _c[k].V;
            }
            if (s.N > 1 && units > 10) return 0;
            ReadOnlySpan<byte> t = b[(1 + 2 * s.N)..];
            s.Ss = t[0]; s.Se = t[1]; s.Ah = t[2] >> 4; s.Al = t[2] & 15;
            if (!_prog) { if (s.Ss != 0 || s.Se != 63 || s.Ah != 0 || s.Al != 0) return 0; }
            else if (s.Ss > s.Se || s.Se > 63 || s.Al > 13 || (s.Ah != 0 && s.Ah != s.Al + 1) || (s.Ss == 0 && s.Se != 0) || (s.Ss != 0 && s.N > 1)) return 0;
            for (int i = 0; i < s.N; i++)
            {
                if (s.Ss == 0 && s.Ah == 0 && !_dc[s.Td[i]].Ok) return 0;
                if (s.Se != 0 && !_ac[s.Ta[i]].Ok) return 0;
            }
            return 2;
        }
        /* other SOF types: lossless, hierarchical, arithmetic coding; DNL */
        if ((marker >= 0xc3 && marker <= 0xcf) || marker == 0xdc) return 0;
        return marker >= 0xc0 ? 1 : 0;
    }

    /// <summary>Parses the JPEG starting at b. Returns null if it is not one we can rebuild exactly. used: bytes
    /// covered, or how far we got: lets the caller limit its effort. The header bytes (everything but the entropy
    /// coded data) are appended to head.</summary>
    public static Jpeg? Parse(ReadOnlySpan<byte> b, out int used, Buf head)
    {
        used = 0;
        int n = b.Length;
        if (n < 4 || b[0] != 0xff || b[1] != 0xd8 || b[2] != 0xff) return null;
        Jpeg j = new(1 << 30);
        int pad = -1, scans = 0, start = head.N;
        long p = 2;
        head.Put(b[..2]);
        for (; ; )
        {
            if (p + 2 > n || b[(int)p] != 0xff) break;
            int m = b[(int)p + 1];
            if (m == 0xd9)
            {
                if (scans == 0) break;
                head.Put(b.Slice((int)p, 2));
                used = (int)p + 2;
                j.Pad = pad < 0 ? 1 : pad;
                return j;
            }
            if (m == 0xff || m < 0xc0 || (m >= 0xd0 && m <= 0xd8) || p + 4 > n) break;
            int l = (int)Be16(b, p + 2);
            if (l < 2 || p + 2 + l > n) break;
            Scan s = new();
            int r = j.Segment(m, b.Slice((int)p + 4, l - 2), s, n);
            if (r == 0) break;
            head.Put(b.Slice((int)p, 2 + l));
            p += 2 + l;
            if (r == 2)
            {
                JR jr = new(b, (int)p, pad);
                bool fine = ++scans <= MAX_SCANS && new Pass(j, s, null).Run(ref jr);
                p = jr.Pos;
                if (!fine) break;
                pad = jr.Pad;
            }
        }
        head.N = start;
        used = (int)p;
        return null;
    }

    /// <summary>Walks the header bytes; writes every scan if o is given.</summary>
    private void Walk(ReadOnlySpan<byte> b, long org, Buf? o)
    {
        int n = b.Length, scans = 0;
        long p = 2;
        if (n < 4) Env.Corrupt();
        o?.Put(b[..2]);
        for (; ; )
        {
            if (p + 2 > n || b[(int)p] != 0xff) Env.Corrupt();
            int m = b[(int)p + 1];
            if (m == 0xd9)
            {
                if (p + 2 != n) Env.Corrupt();
                o?.Put(b.Slice((int)p, 2));
                return;
            }
            if (p + 4 > n) Env.Corrupt();
            int l = (int)Be16(b, p + 2);
            if (l < 2 || p + 2 + l > n) Env.Corrupt();
            Scan s = new();
            bool isSof = m >= 0xc0 && m <= 0xc2;
            int r = o != null && isSof ? 1 : Segment(m, b.Slice((int)p + 4, l - 2), s, org);
            if (r == 0 || (r == 2 && ++scans > MAX_SCANS)) Env.Corrupt();
            o?.Put(b.Slice((int)p, 2 + l));
            p += 2 + l;
            if (r == 2 && o != null) { JR none = default; new Pass(this, s, new JW(o)).Run(ref none); }
        }
    }
    /// <summary>Prepares decoding from the header bytes. org: size of the original file.</summary>
    public static Jpeg FromHeader(ReadOnlySpan<byte> head, long org, int pad, long maxCoef)
    {
        Jpeg j = new(maxCoef) { Pad = pad };
        j.Walk(head, org, null);
        if (j._nc == 0) Env.Corrupt();
        return j;
    }
    public void Write(ReadOnlySpan<byte> head, Buf o)
    {
        /* tables may be redefined between scans: replay them from the start */
        for (int i = 0; i < 4; i++) _dc[i].Ok = _ac[i].Ok = false;
        _ri = 0;
        Walk(head, 0, o);
    }

    // ---------- coefficient model ----------
    private const int JN = 7;                               /* contexts per decision */
    private const int JBITS = 16, JSEL = 64;

    private static uint Mag(int v) => (uint)(v < 0 ? -v : v);
    private static ReadOnlySpan<ushort> Lim => [1, 2, 3, 4, 5, 7, 10, 15, 23, 36, 60, 110, 250, 700];
    private static readonly byte[] BucketTab = MakeBuckets();
    private static byte[] MakeBuckets()
    {                   /* 0 1 2 3 4 5-6 7-9 10-14 15-22 ... */
        byte[] t = new byte[701];
        for (int v = 0; v < t.Length; v++)
        {
            int k = 0;
            while (k < 14 && v >= Lim[k]) k++;
            t[v] = (byte)k;
        }
        return t;
    }
    private static uint Bucket(uint v) => BucketTab[(int)Math.Min(v, 700u)];
    private static uint Sgn(int v) => v > 0 ? 1u : v < 0 ? 2u : 0;

    /// <summary>Pixels should continue across the edge to the block above (or to the left): predicts a coefficient of
    /// the first row (column) from the rest of its column (row).</summary>
    private static int EdgePredict(short* b, short* nb, int* q, int k, int step)
    {
        long s = 0;
        for (int i = 1; i < 8; i++)
        {
            int x = k + i * step;
            s += (((i & 1) != 0 ? -(long)nb[x] : nb[x]) - b[x]) * q[x];
        }
        return (int)((long)nb[k] * q[k] + (s * 181 >> 7));
    }
    private static int DivRound(long a, int q) => (int)(a >= 0 ? (a + q / 2) / q : -((-a + q / 2) / q));

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static void Ctx(uint* h, int i, uint a, uint b, uint c, uint d) =>
        h[i] = (((a * 0x2F0B4C47u ^ b) * 0x3D4D51CBu ^ c) * 0x5BD1E995u ^ d) * 0x2C9277B5u + (uint)i;

    /// <summary>The model: a table per context, mixer weights per kind of decision.</summary>
    private sealed class JM
    {
        private static ReadOnlySpan<ushort> RATE => [
            32768, 21845, 16384, 13107, 10923, 9362, 8192, 7282, 6554, 5958, 5461, 5041, 4681, 4369, 4096, 3855, 3641,
            3449, 3277, 3121, 2979, 2849, 2731, 2621, 2521, 2427, 2341, 2260, 2185, 2114, 2048, 1986, 700];

        public readonly Rc C;
        private readonly Block _mem = new(((JN << JBITS) + JSEL * (JN + 1) + JN + JN) * sizeof(uint));
        private readonly uint* _t;                          /* [JN][1 << JBITS]: P(1) in the low half, count in the high half */
        private readonly int* _w;                           /* [JSEL][JN + 1] */
        public readonly uint* H, Hs;                        /* [JN]: context hashes: magnitude, sign */
        private readonly Prob[] _low = Prob.New(16 * 16);

        public JM(Rc c)
        {
            C = c;
            _t = (uint*)_mem.P;
            _w = (int*)_t + (JN << JBITS);
            H = (uint*)_w + JSEL * (JN + 1);
            Hs = H + JN;
            new Span<uint>(_t, JN << JBITS).Fill(32768);
            for (int i = 0; i < JSEL; i++) for (int k = 0; k < JN; k++) _w[i * (JN + 1) + k] = 65536 / 4;
        }

        [SkipLocalsInit]
        private int Bit(uint* h, uint node, int sel, int bit)
        {
            uint** q = stackalloc uint*[JN];
            int* x = stackalloc int[JN + 1], w = _w + sel * (JN + 1);
            int s = 0;
            uint nh = node * 0x9E3779B1u;
            uint* t = _t;
            for (int i = 0; i < JN; i++, t += 1 << JBITS)
            {
                uint* c = t + ((h[i] + nh) * 0x2545F491u >> (32 - JBITS));
                uint v = *c, n = v >> 16;
                int st = Tables.Stretch16((ushort)v);
                q[i] = c;
                x[i] = n > 2 ? st : st * (int)n >> 2;
                s += (w[i] * x[i]) >> 10;
            }
            x[JN] = 64;
            s += (w[JN] * 64) >> 10;
            int p = Tables.Squash14(s);
            bit = C.Bit((uint)Math.Min(Math.Max(p, 24), 65512), bit);
            int y = bit != 0 ? 65535 : 0, e = ((y - p) * 700) >> 10;
            for (int i = 0; i <= JN; i++) w[i] = Math.Max(Math.Min(w[i] + ((x[i] * e + 8192) >> 14), 1 << 19), -(1 << 19));
            for (int i = 0; i < JN; i++)
            {
                uint v = *q[i], n = v >> 16;
                int pr = (ushort)v;
                pr += ((y - pr) * RATE[(int)n]) >> 16;
                if (n < 32) n++;
                *q[i] = (ushort)pr | n << 16;
            }
            return bit;
        }
        public int Tree(int nbits, int sel, int v)
        {
            int r = 1;
            for (int b = nbits - 1; b >= 0; b--) r = r * 2 + Bit(H, (uint)r + 64, sel, v >> b & 1);
            return r - (1 << nbits);
        }
        /// <summary>fam: decision family (0..7); each family has its own mixer weights.</summary>
        public int Value(int fam, int v)
        {
            int f = fam * 8;
            if (Bit(H, 0, f, v != 0 ? 1 : 0) == 0) return 0;
            int neg = Bit(Hs, 1, f + 1, v < 0 ? 1 : 0);
            uint u = Mag(v), r = 1;
            int n = 0, k = Bitlen(u) - 1;                   /* u = 1..65535 */
            while (n < 15 && Bit(H, 2 + (uint)n, f + 2 + (n > 3 ? 3 : n), k > n ? 1 : 0) != 0) n++;
            for (int b = n - 1; b >= 0; b--)
            {
                int bit = (int)(u >> b & 1);
                if (b >= n - 2) r = r * 2 + (uint)Bit(H, 20 + (uint)n * 4 + (r & 3), f + 6 + (b < n - 1 ? 1 : 0), bit);
                else r = r * 2 + (uint)C.Prob(ref _low[n * 16 + b], bit);
            }
            return neg != 0 ? -(int)r : (int)r;
        }
    }

    /// <summary>Blocks above, to the left, above left; the same block of a similar component.</summary>
    private void CodeComponent(JM m, int ci)
    {
        ref Comp c = ref _c[ci];
        bool dec = m.C.Mode == Rc.DEC;
        long bw = c.Bw;
        int* q = stackalloc int[64];
        for (int i = 0; i < 64; i++) q[i] = _q[c.Tq][i] != 0 ? _q[c.Tq][i] : 1;
        /* a component with the same layout, coded before, is a good hint (Cb for Cr) */
        short[]? other = ci != 0 && _c[ci - 1].Bw == c.Bw && _c[ci - 1].Bh == c.Bh ? _c[ci - 1].Coef : null;
        short* zero = stackalloc short[64];
        new Span<short>(zero, 64).Clear();
        byte[] cnt = new byte[bw * 2], res = new byte[bw * 2]; /* two rows: interior count, DC error */
        byte* inner = stackalloc byte[49];
        int ni = 0;
        for (int k = 0; k < 64; k++) if (ZZ[k] >> 3 != 0 && (ZZ[k] & 7) != 0) inner[ni++] = ZZ[k];
        uint cc = ci > 2 ? 2 : (uint)ci;
        uint* h = m.H, hs = m.Hs;

        fixed (short* coef = c.Coef, ocoef = other)
        {
            for (uint y = 0; y < c.Bh; y++)
            {
                for (uint x = 0; x < bw; x++)
                {
                    long at = (y * bw + x) * 64;
                    short* b = coef + at;
                    short* A = y != 0 ? b - bw * 64 : zero, L = x != 0 ? b - 64 : zero, AL = y != 0 && x != 0 ? b - bw * 64 - 64 : zero;
                    short* O = other != null ? ocoef + at : zero;
                    long now = (y & 1) * bw, old = (~y & 1) * bw;
                    uint cA = y != 0 ? cnt[old + x] : 0u, cL = x != 0 ? cnt[now + x - 1] : 0u, cAL = y != 0 && x != 0 ? cnt[old + x - 1] : 0u, cAR = y != 0 && x + 1 < bw ? cnt[old + x + 1] : cA;
                    uint avg = y != 0 && x != 0 ? (cA + cL + 1) / 2 : cA + cL;
                    uint cO = 0;
                    if (other != null) for (int k = 0; k < 49; k++) cO += O[inner[k]] != 0 ? 1u : 0;

                    /* 1. how many of the 7x7 high frequencies are used? */
                    int nz = 0;
                    if (!dec) for (int k = 0; k < 49; k++) nz += b[inner[k]] != 0 ? 1 : 0;
                    Ctx(h, 0, 1, cc, avg, 0);
                    Ctx(h, 1, 2, cc, cA, cL);
                    Ctx(h, 2, 3, cc, Bucket(cA), Bucket(cAR));
                    Ctx(h, 3, 4, cc, cO, Bucket(avg));
                    Ctx(h, 4, 5, cc, Bucket(cAL), Bucket(avg) << 4 | Bucket(cAR));
                    Ctx(h, 5, 6, cc, (cA + cL + cAL + cAR) / 2, 0);
                    Ctx(h, 6, 7, cc, cL, Bucket(cO));
                    nz = m.Tree(6, 56, nz);
                    if (nz > 49) Env.Corrupt();
                    cnt[now + x] = (byte)nz;
                    uint nzb = Bucket((uint)nz);

                    /* 2. those coefficients */
                    uint p1 = 0, p2 = 0;
                    for (int k = 0, left = nz; k < 49 && left != 0; k++)
                    {
                        int z = inner[k];
                        uint a = Mag(A[z]), l = Mag(L[z]), al = Mag(AL[z]), ot = Mag(O[z]);
                        /* already coded neighbours inside this block (the first row and column come later) */
                        int bl = (z & 7) > 1 ? b[z - 1] : 0, bu = z > 15 ? b[z - 8] : 0, bd = (z & 7) > 1 && z > 15 ? b[z - 9] : 0;
                        uint near = (a * 13 + l * 13 + al * 6 + 8) / 16, inside = Mag(bl) + Mag(bu);
                        uint leftB = left > 12 ? 12 + (uint)left / 8 : (uint)left, pos = cc << 6 | (uint)k;
                        uint nearB = Bucket(near);
                        Ctx(h, 0, pos, 10, leftB, nearB);
                        Ctx(h, 1, pos, 11, a > 15 ? 15 : a, l > 15 ? 15 : l);
                        Ctx(h, 2, pos, 12, leftB, Bucket(p1) << 4 | Bucket(p2));
                        Ctx(h, 3, pos, 13, Bucket(inside), nearB);
                        Ctx(h, 4, pos, 14, Bucket(ot), nearB << 4 | (leftB > 7 ? 7 : leftB));
                        Ctx(h, 5, cc, 15, (uint)left << 6 | (uint)(49 - k), Bucket(near + p1));
                        Ctx(h, 6, pos, 16, nzb, Bucket(inside + p1 + p2));
                        uint sg = Sgn(A[z]) * 3 + Sgn(L[z]);
                        Ctx(hs, 0, pos, 20, sg, 0);
                        Ctx(hs, 1, pos, 21, sg, Sgn(O[z]));
                        Ctx(hs, 2, pos, 22, sg, Sgn(AL[z]));
                        Ctx(hs, 3, pos, 23, sg, Sgn(bl) * 3 + Sgn(bu));
                        Ctx(hs, 4, pos, 24, sg, Sgn(bd));
                        Ctx(hs, 5, pos, 25, sg, (uint)k % 7);
                        Ctx(hs, 6, cc, 26, sg, (uint)k % 7);
                        int v = m.Value(0, b[z]);
                        if (dec) b[z] = (short)v;
                        if (v != 0) left--;
                        p2 = p1;
                        p1 = Mag(v);
                    }

                    /* 3. first row and first column, predicted from the neighbour they touch */
                    for (int dir = 0; dir < 2; dir++)
                    {
                        int step = dir != 0 ? 8 : 1, across = dir != 0 ? 1 : 8; /* dir 0: row 0, touches the block above */
                        short* N = dir != 0 ? L : A, M = dir != 0 ? A : L;
                        bool have = dir != 0 ? x > 0 : y > 0;
                        int n = 0;
                        uint nN = 0, nM = 0, nO = 0;
                        for (int k = 1; k < 8; k++)
                        {
                            if (!dec && b[k * step] != 0) n++;
                            if (N[k * step] != 0) nN++;
                            if (M[k * step] != 0) nM++;
                            if (O[k * step] != 0) nO++;
                        }
                        uint bas = cc << 1 | (uint)dir;
                        Ctx(h, 0, bas, 30, nN, nM);
                        Ctx(h, 1, bas, 31, nN, nzb);
                        Ctx(h, 2, bas, 32, nM, nzb);
                        Ctx(h, 3, bas, 33, nO, nN);
                        Ctx(h, 4, bas, 34, nN + nM, nzb);
                        Ctx(h, 5, bas, 35, nzb, avg);
                        Ctx(h, 6, bas, 36, nzb, 0);
                        n = m.Tree(3, 57 + dir, n);
                        for (int k = 1, left = n; k < 8 && left != 0; k++)
                        {
                            int z = k * step;
                            int pr = have ? DivRound(EdgePredict(b, N, q, z, across), q[z]) : 0;
                            uint pb = Bucket(Mag(pr)), sp = Sgn(pr), pos = bas << 3 | (uint)k;
                            uint near = Bucket((Mag(A[z]) + Mag(L[z]) + 1) / 2), prev = Bucket(k > 1 ? Mag(b[z - step]) : 0);
                            Ctx(h, 0, pos, 40, (uint)left, pb);
                            Ctx(h, 1, pos, 41, near, pb);
                            Ctx(h, 2, pos, 42, (uint)left, near << 4 | prev);
                            Ctx(h, 3, pos, 43, pb, Bucket(Mag(O[z])));
                            Ctx(h, 4, pos, 44, Mag(pr) > 40 ? 40 : Mag(pr), left > 3 ? 1u : 0);
                            Ctx(h, 5, pos, 45, nzb, near << 4 | prev);
                            Ctx(h, 6, bas, 46, left == 8 - k ? 1u : 0, pb << 4 | prev);
                            uint d2 = Sgn(N[z]) << 4 | pb, d4 = Sgn(O[z]) << 4 | (pb > 3 ? 1u : 0);
                            Ctx(hs, 0, bas, 50, sp, pb);
                            Ctx(hs, 1, pos, 51, sp, pb);
                            Ctx(hs, 2, bas, 52, sp, d2);
                            Ctx(hs, 3, pos, 53, sp, d2);
                            Ctx(hs, 4, bas, 54, sp, d4);
                            Ctx(hs, 5, pos, 55, sp, d4);
                            Ctx(hs, 6, bas, 56, sp, 0);
                            int v = m.Value(1 + dir, b[z]);
                            if (dec) b[z] = (short)v;
                            if (v != 0) left--;
                        }
                    }

                    /* 4. DC: average brightness, from both edges */
                    int pa = y != 0 ? EdgePredict(b, A, q, 0, 8) : 0, pl = x != 0 ? EdgePredict(b, L, q, 0, 1) : 0;
                    int pred = DivRound(y != 0 && x != 0 ? ((long)pa + pl) / 2 : (long)pa + pl, q[0]);
                    pred = pred > 32767 ? 32767 : pred < -32768 ? -32768 : pred; /* keeps the difference below 65536 */
                    uint gap = y != 0 && x != 0 ? Bucket(Mag(DivRound((long)pa - pl, q[0]))) : 15;
                    uint rA = y != 0 ? res[old + x] : 15u, rL = x != 0 ? res[now + x - 1] : 15u;
                    Ctx(h, 0, cc, 60, gap, 0);
                    Ctx(h, 1, cc, 61, rA, rL);
                    Ctx(h, 2, cc, 62, gap, nzb);
                    Ctx(h, 3, cc, 63, gap, rA + rL);
                    Ctx(h, 4, cc, 64, nzb, rA + rL);
                    Ctx(h, 5, cc, 65, Bucket(Mag(b[1]) + Mag(b[8])), gap);
                    Ctx(h, 6, cc, 66, 0, 0);
                    int dA = y != 0 ? pa - pred * q[0] : 0;
                    for (int i = 0; i < JN; i++) Ctx(hs, i, cc, 70 + (uint)i, i < 3 ? gap : i < 5 ? Sgn(dA) : 0, (i & 1) != 0 ? nzb : 0);
                    int d = m.Value(3, b[0] - pred);
                    if (dec)
                    {
                        long v = (long)pred + d;
                        if (v > 32767 || v < -32768) Env.Corrupt();
                        b[0] = (short)v;
                    }
                    res[now + x] = (byte)Bucket(Mag(d));
                }
            }
        }
    }

    /// <summary>Coefficients &lt;-> arithmetic coder.</summary>
    public void Code(Rc c)
    {
        JM m = new(c);
        for (int i = 0; i < _nc; i++) CodeComponent(m, i);
        GC.KeepAlive(m);
    }
}
