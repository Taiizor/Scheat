// GIF image data: LZW decoding and exact re-encoding (gif.c). The region starts at the byte holding
// the minimum code size and ends with the block terminator.
// Copyright (c) 2026 Taiizor. MIT License.
using System;

namespace Scheat;

internal sealed class GifParsed
{
    public byte[] Px = [];
    public int N;                           /* bytes in Px */
    public uint[] Clear = [];               /* codes before each clear code */
    public int Nc;
    public int Bits;
    public long Used;                       /* also after a failure: bytes looked at */
}

internal sealed class GifModel
{
    private readonly Prob[] _clear = [
        new() { Fast = 1000, Slow = 1000 },     /* clear codes are rare ... */
        new() { Fast = 32768, Slow = 32768 }];  /* ... unless the table is full */
    private readonly uint[] _hash = new uint[16384];
    private readonly ushort[] _used = new ushort[4096];  /* places taken in _hash */
    private int _nused;

    public static bool Parse(ReadOnlySpan<byte> b, long maxPx, GifParsed p)
    {
        if (b.Length < 4 || b[0] < 2 || b[0] > 8) return false;
        /* sub-blocks: all full except the last one */
        long i = 1, total = 0;
        for (; ; )
        {
            if (i >= b.Length) return false;
            int l = b[(int)i];
            if (l == 0) break;
            if (i + 1 + l >= b.Length) return false;
            if (l < 255 && b[(int)i + 1 + l] != 0) return false;
            total += l;
            i += 1 + l;
            p.Used = i;
        }
        if (total < 16) return false;
        p.Used = i + 1;
        p.Bits = b[0];
        byte[] z = GC.AllocateUninitializedArray<byte>((int)total);
        for (int a = 1, o = 0; b[a] != 0; a += 1 + b[a]) { b.Slice(a + 1, b[a]).CopyTo(z.AsSpan(o)); o += b[a]; }

        ushort[] prefix = new ushort[4096], len = new ushort[4096];
        byte[] suffix = new byte[4096];
        uint clear = 1u << b[0], eoi = clear + 1, next = eoi + 1, codes = 0;
        int size = b[0] + 1, prev = -1;
        bool ok = false;
        BitR r = new(z);
        for (uint k = 0; k < clear; k++) { len[k] = 1; suffix[k] = (byte)k; }
        for (; ; )
        {
            uint c = r.Get(size);
            if (r.Bad) break;
            if (c == clear)
            {
                if (p.Nc == p.Clear.Length) Array.Resize(ref p.Clear, p.Clear.Length * 2 + 16);
                p.Clear[p.Nc++] = codes;
                next = eoi + 1;
                size = b[0] + 1;
                prev = -1;
                continue;
            }
            if (c == eoi) { ok = true; break; }
            if (c > next || (c == next && (prev < 0 || next >= 4096)) || (prev < 0 && c >= clear)) break;
            codes++;
            int l = c < next ? len[c] : len[prev] + 1;
            if ((long)p.N + l > maxPx) break;
            if ((long)p.N + l > p.Px.Length)
            {
                if ((long)p.N + l > Array.MaxLength) Env.Fail(ScheatErrorCode.OutOfMemory);
                byte[] q = GC.AllocateUninitializedArray<byte>((int)Math.Min(((long)p.Px.Length + l) * 2, Array.MaxLength));
                p.Px.AsSpan(0, p.N).CopyTo(q);
                p.Px = q;
            }
            byte[] px = p.Px;
            uint x = c < next ? c : (uint)prev;
            int o = p.N + l;
            if (c == next) o--;                         /* the string that is just being defined */
            while (o > p.N) { px[--o] = suffix[x]; x = prefix[x]; }
            if (c == next) px[p.N + l - 1] = px[p.N];
            if (prev >= 0 && next < 4096)
            {
                prefix[next] = (ushort)prev;
                suffix[next] = px[p.N];
                len[next] = (ushort)(len[prev] + 1);
                next++;
            }
            if (next == 1u << size && size < 12) size++;
            prev = (int)c;
            p.N += l;
        }
        if (!ok || p.N == 0)
        {
            p.Used += p.N;
            p.Px = [];
            p.Clear = [];
            p.N = p.Nc = p.Bits = 0;
            return false;
        }
        return true;
    }

    /// <summary>Files can ask for this after every code, so it must not take time for an almost empty table.</summary>
    private void ClearHash()
    {
        if (_nused > 1000) Array.Clear(_hash);
        else for (int i = 0; i < _nused; i++) _hash[_used[i]] = 0;
        _nused = 0;
    }

    /// <summary>Replays a greedy LZW encoder; only the moments of the clear codes are coded.</summary>
    public void Code(Rc c, ReadOnlySpan<byte> px, int bits, GifParsed? p, Buf? o)
    {
        o?.U8((uint)bits);
        BitW w = new(o ?? new Buf());
        int from = w.Out.N;
        uint clear = 1u << bits, eoi = clear + 1;
        uint next = eoi + 1, seen = eoi + 1, codes = 0; /* next: encoder's table, seen: decoder's */
        int i = 0, ci = 0, size = bits + 1;
        bool fresh = true;
        uint[] hash = _hash;
        ClearHash();
        for (; ; )
        {
            /* a clear code here? (always asked, usually answered as expected) */
            while (c.Prob(ref _clear[next >= 4096 || codes == 0 ? 1 : 0], p != null && ci < p.Nc && p.Clear[ci] == codes))
            {
                ci++;
                w.Put(clear, size);
                next = seen = eoi + 1;
                size = bits + 1;
                fresh = true;
                ClearHash();
                if (w.Out.N - from > px.Length * 4L + 65536) Env.Corrupt();
            }
            if (i >= px.Length) break;
            uint code = px[i++];
            while (i < px.Length)
            {                     /* longest known string */
                uint key = code << 8 | px[i];           /* entries are never 0: codes start above 5 */
                uint h = key * 0x9E3779B1u >> 18;
                while (hash[h] != 0 && hash[h] >> 12 != key) h = (h + 1) & 16383;
                if (hash[h] == 0)
                {
                    if (next < 4096)
                    {
                        hash[h] = key << 12 | next;
                        _used[_nused++] = (ushort)h;
                    }
                    next++;
                    break;
                }
                code = hash[h] & 4095;
                i++;
            }
            w.Put(code & ((1u << size) - 1), size);
            codes++;
            if (!fresh && seen < 4096) seen++;
            fresh = false;
            if (seen == 1u << size && size < 12) size++;
        }
        w.Put(eoi, size);
        w.Align();
        if (o == null) return;
        o.Spread(from, 255, 1, 0);                      /* into sub-blocks: length, up to 255 bytes */
        for (long a = from; a < o.N; a += 256) o.B[a] = (byte)(Math.Min(o.N - a, 256) - 1);
        o.U8(0);
    }
}
