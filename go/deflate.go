package scheat

// Taking deflate streams apart so that they can be rebuilt bit for bit.
// Counterpart of c/src/deflate.c.
//
// A deflate stream is a list of decisions: "literal" or "copy n bytes from d
// bytes back". Different programs decide differently for the same data. We
// keep the uncompressed data, PREDICT the decisions by imitating zlib's match
// search, and store only where the prediction fails. Streams written by zlib
// cost almost nothing; other encoders cost a few percent.

import (
	"bytes"
	"math"
	"math/bits"
)

var (
	lenBase  = [29]uint16{3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258}
	lenExtra = [29]uint8{0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0}
	dstBase  = [30]uint16{1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577}
	dstExtra = [30]uint8{0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13}
	blOrder  = [19]uint8{16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15}
)

func lenSym(l uint32) int {
	i := 28
	for uint32(lenBase[i]) > l {
		i--
	}
	return i
}
func distSym(d uint32) int {
	if d < 5 {
		return int(d) - 1
	}
	n := bits.Len32(d-1) - 1
	return n*2 + int((d-1)>>(n-1)&1)
}

// ---------- Huffman ----------

const tableBits = 15

type huffTable [1 << tableBits]uint16

// build fills the decoding table: 15 bits of input -> symbol << 4 | length.
// It returns false for an invalid set of lengths.
func (t *huffTable) build(ln []uint8) bool {
	var cnt, next [16]uint32
	var code, used, total uint32
	for _, l := range ln {
		cnt[l&15]++
	}
	cnt[0] = 0
	for b := 1; b < 16; b++ {
		code = (code + cnt[b-1]) << 1
		next[b] = code
		used += cnt[b] << (15 - b)
		total += cnt[b]
	}
	if used > 1<<15 {
		return false
	}
	if used < 1<<15 {
		if !(total <= 1 && cnt[1] == total) { // incomplete: only a single code may be
			return false
		}
		clear(t[:])
	}
	for i, l := range ln {
		if l == 0 {
			continue
		}
		c := next[l&15]
		next[l&15]++
		r := uint32(bits.Reverse16(uint16(c)) >> (16 - l))
		for ; r < 1<<tableBits; r += 1 << l {
			t[r] = uint16(i<<4) | uint16(l)
		}
	}
	return true
}

func huffCodes(out []uint16, ln []uint8) {
	var cnt, next [16]uint32
	code := uint32(0)
	for _, l := range ln {
		cnt[l&15]++
	}
	cnt[0] = 0
	for b := 1; b < 16; b++ {
		code = (code + cnt[b-1]) << 1
		next[b] = code
	}
	for i, l := range ln {
		out[i] = 0
		if l != 0 {
			out[i] = bits.Reverse16(uint16(next[l&15])) >> (16 - l)
			next[l&15]++
		}
	}
}

func fixedLens(l *[288]uint8, d *[32]uint8) {
	for i := range l {
		switch {
		case i < 144 || i >= 280:
			l[i] = 8
		case i < 256:
			l[i] = 9
		default:
			l[i] = 7
		}
	}
	for i := range d {
		d[i] = 5
	}
}

// zlibTree builds code lengths exactly the way zlib does, ties included, for
// the frequencies freq0. It returns the largest used symbol.
func zlibTree(freq0 []uint32, maxlen int, ln []uint8) int {
	const hs = 573
	var (
		freq          [hs]uint32
		heap          [hs + 1]int
		dad, bl       [hs]int
		cnt           [16]int
		depth         [hs]uint8
		n, hm, mc, ov = 0, hs, -1, 0
	)
	elems := copy(freq[:], freq0)
	smaller := func(a, b int) bool { return freq[a] < freq[b] || (freq[a] == freq[b] && depth[a] <= depth[b]) }
	down := func(k int) {
		v := heap[k]
		for j := k * 2; j <= n; j *= 2 {
			if j < n && smaller(heap[j+1], heap[j]) {
				j++
			}
			if smaller(v, heap[j]) {
				break
			}
			heap[k] = heap[j]
			k = j
		}
		heap[k] = v
	}
	for i := range elems {
		if freq[i] != 0 {
			n++
			heap[n] = i
			mc = i
		}
	}
	for n < 2 {
		v := 0
		if mc < 2 {
			mc++
			v = mc
		}
		n++
		heap[n] = v
		freq[v] = 1
	}
	for i := n / 2; i >= 1; i-- {
		down(i)
	}
	for node := elems; ; node++ {
		a := heap[1]
		heap[1] = heap[n]
		n--
		down(1)
		b := heap[1]
		hm--
		heap[hm] = a
		hm--
		heap[hm] = b
		freq[node] = freq[a] + freq[b]
		depth[node] = max(depth[a], depth[b]) + 1
		dad[a], dad[b] = node, node
		heap[1] = node
		down(1)
		if n < 2 {
			break
		}
	}
	hm--
	heap[hm] = heap[1]
	h := hm + 1
	for ; h < hs; h++ {
		v := heap[h]
		b := bl[dad[v]] + 1
		if b > maxlen {
			b = maxlen
			ov++
		}
		bl[v] = b
		if v <= mc {
			cnt[b]++
		}
	}
	if ov != 0 {
		for ; ov > 0; ov -= 2 {
			b := maxlen - 1
			for cnt[b] == 0 {
				b--
			}
			cnt[b]--
			cnt[b+1] += 2
			cnt[maxlen]--
		}
		for b := maxlen; b != 0; b-- {
			for k := cnt[b]; k != 0; {
				h--
				if v := heap[h]; v <= mc {
					bl[v] = b
					k--
				}
			}
		}
	}
	for i := range elems {
		ln[i] = uint8(bl[i])
	}
	return mc
}

// zlibHeader writes a dynamic block header the way zlib does. lm and dm are
// the largest symbols in ll and dl. It returns the size in bits.
func zlibHeader(w *bitWriter, ll []uint8, lm int, dl []uint8, dm int) int {
	var (
		sym, ext [640]uint8
		bl       [19]uint8
		f        [19]uint32
		n        int
	)
	add := func(s, e int) {
		sym[n], ext[n] = uint8(s), uint8(e)
		n++
	}
	for t := range 2 {
		a, mc := ll, lm
		if t == 1 {
			a, mc = dl, dm
		}
		prev, next, cnt, maxc, minc := -1, int(a[0]), 0, 7, 4
		if next == 0 {
			maxc, minc = 138, 3
		}
		for i := 0; i <= mc; i++ {
			cur := next
			next = 255
			if i < mc {
				next = int(a[i+1])
			}
			cnt++
			if cnt < maxc && cur == next {
				continue
			}
			switch {
			case cnt < minc:
				for ; cnt > 0; cnt-- {
					add(cur, 0)
				}
			case cur != 0:
				if cur != prev {
					add(cur, 0)
					cnt--
				}
				add(16, cnt-3)
			case cnt <= 10:
				add(17, cnt-3)
			default:
				add(18, cnt-11)
			}
			cnt = 0
			prev = cur
			switch {
			case next == 0:
				maxc, minc = 138, 3
			case cur == next:
				maxc, minc = 6, 3
			default:
				maxc, minc = 7, 4
			}
		}
	}
	extra := func(s uint8) int {
		switch s {
		case 16:
			return 2
		case 17:
			return 3
		case 18:
			return 7
		}
		return 0
	}
	for _, s := range sym[:n] {
		f[s]++
	}
	zlibTree(f[:], 7, bl[:])
	m := 18
	for m >= 3 && bl[blOrder[m]] == 0 {
		m--
	}
	total := 14 + 3*(m+1)
	for _, s := range sym[:n] {
		total += int(bl[s]) + extra(s)
	}
	var code [19]uint16
	huffCodes(code[:], bl[:])
	w.put(uint32(lm+1-257), 5)
	w.put(uint32(dm), 5)
	w.put(uint32(m+1-4), 4)
	for _, k := range blOrder[:m+1] {
		w.put(uint32(bl[k]), 3)
	}
	for i, s := range sym[:n] {
		w.put(uint32(code[s]), int(bl[s]))
		if s >= 16 {
			w.put(uint32(ext[i]), extra(s))
		}
	}
	return total
}

// ---------- parsing ----------

type dfBlock struct {
	typ, final   int
	ntok, stored int
	hbit, hlen   int // place and size of the Huffman tables, in bits
}
type dfParsed struct {
	raw  []byte
	tok  []uint32 // 0: literal, else length << 16 | distance
	blk  []dfBlock
	used int // bytes consumed
}

type dfPreset struct{ good, lazy, nice, chain, slow, mem, filt, rle int }

// df is working state, reused between streams.
type df struct {
	hdrT, litT, distT huffTable
	fixLitT, fixDistT huffTable // for the fixed code, built once: random data often asks for it
	fixed             bool
	// predictor: zlib's hash chains. Positions are offset by `base`, so that
	// entries of earlier streams expire without clearing the tables.
	head      [1 << 16]uint32
	prev      [1 << 15]uint32
	s         []byte
	ins, cpos int // cpos: position of the match found in advance
	base      uint32
	maxd      uint32
	ctok      uint32
	mask      uint32
	shift     uint
	p         dfPreset
	tok       []uint32
}

func (d *df) readHeader(r *bitReader, ll *[288]uint8, dl *[32]uint8) bool {
	t := &d.hdrT
	hl, hd, hc := int(r.get(5))+257, int(r.get(5))+1, int(r.get(4))+4
	var bl [19]uint8
	var all [320]uint8
	if hl > 286 || hd > 30 {
		return false
	}
	for i := range hc {
		bl[blOrder[i]] = uint8(r.get(3))
	}
	if r.bad || !t.build(bl[:]) {
		return false
	}
	for i := 0; i < hl+hd; {
		x := t[r.peek(tableBits)]
		if x == 0 {
			return false
		}
		r.pos += int(x & 15)
		s, v, c := int(x>>4), uint8(0), 1
		switch {
		case s < 16:
			v = uint8(s)
		case s == 16:
			if i == 0 {
				return false
			}
			v, c = all[i-1], 3+int(r.get(2))
		case s == 17:
			c = 3 + int(r.get(3))
		default:
			c = 11 + int(r.get(7))
		}
		if r.bad || i+c > hl+hd {
			return false
		}
		for ; c > 0; c-- {
			all[i] = v
			i++
		}
	}
	*ll = [288]uint8{}
	*dl = [32]uint8{}
	copy(ll[:], all[:hl])
	copy(dl[:], all[hl:hl+hd])
	return ll[256] != 0
}

// parse decodes the raw deflate stream at b into p, whose memory is reused. It
// returns false if it is not a valid stream; len(p.raw) then tells how far it got.
func (d *df) parse(p *dfParsed, b []byte, maxRaw int) bool {
	r := bitReader{b: b}
	p.raw, p.tok, p.blk = p.raw[:0], p.tok[:0], p.blk[:0]
	for fin := false; !fin; {
		k := dfBlock{final: int(r.get(1)), typ: int(r.get(2))}
		fin = k.final != 0
		if r.bad || k.typ == 3 {
			return false
		}
		if k.typ == 0 {
			pad := r.peek(-r.pos & 7)
			r.pos = (r.pos + 7) &^ 7
			l, c := int(r.get(16)), int(r.get(16))
			i := r.pos >> 3
			if r.bad || pad != 0 || l^c != 0xffff || l > len(b)-i || l > maxRaw-len(p.raw) {
				return false
			}
			p.raw = append(p.raw, b[i:i+l]...)
			r.pos += l * 8
			k.stored = l
		} else {
			var ll [288]uint8
			var dl [32]uint8
			k.hbit = r.pos
			litT, distT := &d.litT, &d.distT
			if k.typ == 1 {
				if !d.fixed {
					fixedLens(&ll, &dl)
					d.fixLitT.build(ll[:])
					d.fixDistT.build(dl[:])
					d.fixed = true
				}
				litT, distT = &d.fixLitT, &d.fixDistT
			} else if !d.readHeader(&r, &ll, &dl) || !litT.build(ll[:]) || !distT.build(dl[:]) {
				return false
			}
			k.hlen = r.pos - k.hbit
			if !d.parseTokens(p, &r, litT, distT, maxRaw, &k) {
				return false
			}
			if r.bad || r.pos > len(b)*8 {
				return false
			}
		}
		p.blk = append(p.blk, k)
	}
	if r.peek(-r.pos&7) != 0 { // padding must be zero
		return false
	}
	p.used = (r.pos + 7) >> 3
	return true
}

// parseTokens decodes the tokens of one block, including the end-of-block code.
func (d *df) parseTokens(p *dfParsed, r *bitReader, litT, distT *huffTable, maxRaw int, k *dfBlock) (ok bool) {
	raw, tok, end := p.raw, p.tok, len(r.b)*8
	defer func() { p.raw, p.tok = raw, tok }()
	for {
		x := litT[r.peek(tableBits)]
		if x == 0 {
			return false
		}
		r.pos += int(x & 15)
		s := int(x >> 4)
		if s == 256 {
			return true
		}
		if r.pos > end || s > 285 {
			return false
		}
		if s < 256 {
			raw = append(raw, byte(s))
			tok = append(tok, 0)
		} else {
			s -= 257
			l := int(lenBase[s]) + int(r.get(int(lenExtra[s])))
			x = distT[r.peek(tableBits)]
			if x == 0 || x>>4 > 29 {
				return false
			}
			r.pos += int(x & 15)
			s = int(x >> 4)
			dd := int(dstBase[s]) + int(r.get(int(dstExtra[s])))
			if dd > len(raw) || r.bad {
				return false
			}
			raw = appendMatch(raw, l, dd)
			tok = append(tok, uint32(l)<<16|uint32(dd))
		}
		k.ntok++
		if len(raw) > maxRaw {
			return false
		}
	}
}

// appendMatch appends l bytes from dist bytes back.
func appendMatch(b []byte, l, dist int) []byte {
	at := len(b) - dist
	for l > dist { // source and copy overlap
		b = append(b, b[at:at+dist]...)
		l -= dist
	}
	return append(b, b[at:at+l]...)
}

// ---------- predicting the decisions ----------

// dfPresets: zlib's levels with both memory settings, its filtered / RLE /
// Huffman-only strategies, and a few generic searches for other encoders.
// Columns: good, lazy, nice, chain (zlib's configuration table); lazy matching;
// memLevel; Z_FILTERED; 1: Z_RLE, 2: Z_HUFFMAN_ONLY. The index is part of the format.
var dfPresets = [...]dfPreset{
	{8, 16, 128, 128, 1, 8, 0, 0}, {32, 258, 258, 4096, 1, 8, 0, 0}, {4, 4, 8, 4, 0, 8, 0, 0}, {8, 16, 32, 32, 1, 8, 0, 0},
	{4, 5, 16, 8, 0, 8, 0, 0}, {4, 6, 32, 32, 0, 8, 0, 0}, {4, 4, 16, 16, 1, 8, 0, 0}, {8, 32, 128, 256, 1, 8, 0, 0},
	{32, 128, 258, 1024, 1, 8, 0, 0}, {8, 16, 128, 128, 1, 9, 0, 0}, {32, 258, 258, 4096, 1, 9, 0, 0}, {4, 4, 8, 4, 0, 9, 0, 0},
	{8, 16, 32, 32, 1, 9, 0, 0}, {4, 5, 16, 8, 0, 9, 0, 0}, {4, 6, 32, 32, 0, 9, 0, 0}, {4, 4, 16, 16, 1, 9, 0, 0},
	{8, 32, 128, 256, 1, 9, 0, 0}, {32, 128, 258, 1024, 1, 9, 0, 0}, {8, 16, 128, 128, 1, 8, 1, 0}, {32, 258, 258, 4096, 1, 8, 1, 0},
	{8, 16, 32, 32, 1, 8, 1, 0}, {4, 4, 16, 16, 1, 8, 1, 0}, {8, 32, 128, 256, 1, 8, 1, 0}, {32, 128, 258, 1024, 1, 8, 1, 0},
	{8, 16, 128, 128, 1, 9, 1, 0}, {32, 258, 258, 4096, 1, 9, 1, 0}, {8, 16, 32, 32, 1, 9, 1, 0}, {4, 4, 16, 16, 1, 9, 1, 0},
	{8, 32, 128, 256, 1, 9, 1, 0}, {32, 128, 258, 1024, 1, 9, 1, 0}, {0, 0, 0, 0, 0, 8, 0, 1}, {0, 0, 0, 0, 0, 8, 0, 2},
	{258, 258, 258, 4096, 0, 9, 0, 0}, {258, 258, 258, 4096, 1, 9, 0, 0}, {4, 258, 258, 16, 1, 9, 0, 0}, {4, 258, 258, 64, 1, 9, 0, 0},
}

func (q *df) predStart(s []byte, preset, wbits int) {
	if q.base > 3000000000 || q.base == 0 {
		clear(q.head[:])
		q.base = 1
	}
	q.s, q.ins, q.cpos = s, 0, -1
	q.maxd = 1<<wbits - 262
	q.p = dfPresets[preset]
	q.shift, q.mask = 5, 32767
	if q.p.mem == 9 {
		q.shift, q.mask = 6, 65535
	}
}
func (q *df) predEnd() { q.base += uint32(len(q.s)) + 1 }
func (q *df) hash(i int) uint32 {
	s := q.s[i : i+3]
	return (uint32(s[0])<<(2*q.shift&31) ^ uint32(s[1])<<(q.shift&31) ^ uint32(s[2])) & q.mask
}
func (q *df) predInsert(to int) {
	n := min(to, len(q.s)-2)
	for i := q.ins; i < n; i++ {
		h := q.hash(i) & 65535
		q.prev[i&32767] = q.head[h]
		q.head[h] = q.base + uint32(i)
	}
	q.ins = max(q.ins, to)
}

// predSearch returns the longest match at i if longer than best, else 0
// (mirrors zlib's longest_match).
func (q *df) predSearch(i, best int) uint32 {
	look := len(q.s) - i
	if look < 3 {
		return 0
	}
	maxl := min(look, 258)
	nice := min(q.p.nice, maxl)
	chain := q.p.chain
	if best >= q.p.good {
		chain >>= 2
	}
	// the first candidate may be maxd away, later ones must be closer; position 0 is never matched
	here, lim := q.base+uint32(i), q.base
	if i > int(q.maxd) {
		lim = here - q.maxd
	}
	c, bd := q.head[q.hash(i)&65535], uint32(0)
	if best >= maxl || c <= q.base || here-c > q.maxd {
		return 0
	}
	s := q.s[i : i+maxl]
	s0, sb := s[0], s[best]
	for {
		at := i - int(here-c)
		m := q.s[at : at+maxl]
		if m[best] == sb && m[0] == s0 {
			if l := matchLen(m, s, maxl); l > best {
				best = l
				bd = here - c
				if l >= nice {
					break
				}
				sb = s[best]
			}
		}
		nx := q.prev[(c-q.base)&32767]
		if nx <= lim || nx >= c {
			break
		}
		if chain--; chain <= 0 {
			break
		}
		c = nx
	}
	if bd == 0 || (q.p.slow != 0 && best <= 5 && (q.p.filt != 0 || (best == 3 && bd > 4096))) {
		return 0
	}
	return uint32(best)<<16 | bd
}
func (q *df) predNext(i int) uint32 {
	if q.p.rle != 0 {
		if q.p.rle == 2 || i == 0 {
			return 0
		}
		l := 0
		for l < 258 && i+l < len(q.s) && q.s[i+l] == q.s[i-1] {
			l++
		}
		if l >= 3 {
			return uint32(l)<<16 | 1
		}
		return 0
	}
	q.predInsert(i)
	t := q.ctok
	if q.cpos != i {
		t = q.predSearch(i, 2)
	}
	if q.p.slow == 0 || t == 0 {
		return t
	}
	l := int(t >> 16)
	if l >= q.p.lazy {
		return t
	}
	q.predInsert(i + 1)
	t2 := uint32(0)
	if i+1 < len(q.s) {
		t2 = q.predSearch(i+1, l)
	}
	if t2 == 0 {
		return t
	}
	q.cpos = i + 1
	q.ctok = t2
	return 0
}

// predTake: the fast levels do not index the inside of long matches.
func (q *df) predTake(i int, tok uint32) {
	l := 1
	if tok != 0 {
		l = int(tok >> 16)
	}
	if q.p.slow == 0 && q.p.rle == 0 && l > q.p.lazy {
		q.predInsert(i + 1)
		q.ins = i + l
	}
}

// guess: which encoder settings predict the first tokens best?
func (q *df) guess(p *dfParsed, wbits, first int) int {
	best, bm, lim := first, math.MaxInt, min(len(p.tok), 4000)
	for k := -1; k < len(dfPresets); k++ {
		preset := k
		if k < 0 {
			preset = first
		}
		if k == first {
			continue
		}
		i, bad, ti := 0, 0, 0
		q.predStart(p.raw, preset, wbits)
		for b := 0; b < len(p.blk) && ti < lim && bad < bm; b++ {
			i += p.blk[b].stored
			for j := 0; j < p.blk[b].ntok && ti < lim && bad < bm; j++ {
				t := p.tok[ti]
				ti++
				if q.predNext(i) != t {
					bad++
				}
				q.predTake(i, t)
				if t != 0 {
					i += int(t >> 16)
				} else {
					i++
				}
			}
		}
		q.predEnd()
		if bad < bm {
			bm, best = bad, preset
		}
		if bm == 0 {
			break
		}
	}
	return best
}

// ---------- coding the decisions ----------

// dfModel holds adaptive statistics, shared by a batch.
type dfModel struct {
	hit               [10][16]prob
	lit               [3]prob
	len               [256]prob
	distBits, distTop [16]prob
	typ               [4][4]prob
	sameDist          prob
	fin, sameNt, hdr  prob
	nt, hlen          numModel
}

func newDfModel() *dfModel {
	m := &dfModel{}
	for i := range m.hit {
		probInit(m.hit[i][:])
	}
	probInit(m.lit[:])
	probInit(m.len[:])
	probInit(m.distBits[:])
	probInit(m.distTop[:])
	for i := range m.typ {
		probInit(m.typ[i][:])
	}
	m.sameDist, m.fin, m.sameNt, m.hdr = prob{32768, 32768}, prob{32768, 32768}, prob{32768, 32768}, prob{32768, 32768}
	m.nt.init()
	m.hlen.init()
	return m
}

// code encodes (p, src given) or decodes (p == nil) the decisions for raw. If w
// is given, the deflate stream itself is written to it.
func (d *df) code(m *dfModel, c *rc, raw []byte, preset, wbits int, p *dfParsed, src []byte, w *bitWriter) {
	var (
		n         = len(raw)
		i, bi, ti int
		lastNt    = uint32(16383)
		hist      uint32
		lastType  = 3
		fin, enc  = false, p != nil
		b         dfBlock // the block being encoded
	)
	d.predStart(raw, preset, wbits)
	for !fin {
		if enc {
			b = p.blk[bi]
			bi++
		}
		fin = c.prob(&m.fin, b.final) != 0
		typ := c.prob(&m.typ[lastType][0], b.typ>>1) * 2
		typ |= c.prob(&m.typ[lastType][1+typ>>1], b.typ&1)
		if typ == 3 {
			corrupt()
		}
		lastType = typ
		if w != nil {
			w.put(uint32(b2i(fin)), 1)
			w.put(uint32(typ), 2)
		}
		if typ == 0 {
			l := int(c.bits(16, uint32(b.stored)))
			if l > n-i {
				corrupt()
			}
			if w != nil {
				w.align()
				w.put(uint32(l), 16)
				w.put(uint32(l)^0xffff, 16)
				w.out.put(raw[i : i+l])
			}
			i += l
			if fin && i != n {
				corrupt()
			}
			continue
		}
		var (
			want uint32
			lf   [286]uint32
			df   [30]uint32
		)
		tok := d.tok[:0]
		lf[256] = 1
		if !fin {
			if c.prob(&m.sameNt, b2i(uint32(b.ntok) == lastNt)) != 0 {
				want = lastNt
			} else {
				want = c.num(&m.nt, uint32(b.ntok))
			}
			lastNt = want
		}
		start := i
		for (fin && i < n) || (!fin && uint32(len(tok)) < want) {
			if i >= n {
				corrupt()
			}
			g := d.predNext(i)
			gl := g >> 16
			t := uint32(0)
			if enc {
				t = p.tok[ti]
				ti++
			}
			k := 9
			switch {
			case g == 0:
				k = 0
			case gl < 8:
				k = int(gl) - 2
			case gl < 16:
				k = 6
			case gl < 32:
				k = 7
			case gl < 258:
				k = 8
			}
			ok := c.prob(&m.hit[k][hist&15], b2i(t == g))
			hist = hist*2 + uint32(1-ok)
			if ok != 0 {
				t = g
			} else {
				t = d.missed(m, c, raw, i, g, t, enc)
			}
			d.predTake(i, t)
			tok = append(tok, t)
			if t != 0 {
				lf[257+lenSym(t>>16)]++
				df[distSym(t&65535)]++
				i += int(t >> 16)
			} else {
				lf[raw[i]]++
				i++
			}
		}
		d.tok = tok
		var ll [288]uint8
		var dl [32]uint8
		if typ == 2 {
			d.codeHeader(m, c, &lf, &df, &ll, &dl, &b, src, enc, w)
		} else {
			fixedLens(&ll, &dl)
		}
		if w != nil {
			writeTokens(w, tok, raw[start:], &ll, &dl)
		}
	}
	if w != nil {
		w.align()
	}
	d.predEnd()
}

// missed codes the token t at i, where the prediction g was wrong.
func (d *df) missed(m *dfModel, c *rc, raw []byte, i int, g, t uint32, enc bool) uint32 {
	if g != 0 {
		k := 2
		if gl := g >> 16; gl < 5 {
			k = 0
		} else if gl < 16 {
			k = 1
		}
		if c.prob(&m.lit[k], b2i(t == 0)) != 0 {
			return 0
		}
	}
	tl, v := 0, uint32(0)
	if enc {
		tl, v = int(t>>16)-3, t&65535-1
	}
	l := 3 + c.tree(m.len[:], 8, tl)
	var dd uint32
	if g != 0 && c.prob(&m.sameDist, b2i(t&65535 == g&65535)) != 0 {
		dd = g & 65535
	} else {
		nb := c.tree(m.distBits[:], 4, bits.Len32(v))
		if nb > 0 {
			dd = 1
		}
		if nb > 1 {
			dd = dd*2 + uint32(c.prob(&m.distTop[nb], int(v>>(nb-2)&1)))
		}
		if nb > 2 {
			dd = dd<<(nb-2) | c.bits(nb-2, v&(1<<(nb-2)-1))
		}
		dd++
	}
	if l > len(raw)-i || int(dd) > i || dd > 32768 {
		corrupt()
	}
	if !enc && !bytes.Equal(raw[i:i+l], raw[i-int(dd):i-int(dd)+l]) {
		corrupt()
	}
	return uint32(l)<<16 | dd
}

// codeHeader: would zlib have built the Huffman codes like this? If not, keep the header bits.
func (d *df) codeHeader(m *dfModel, c *rc, lf *[286]uint32, df *[30]uint32, ll *[288]uint8, dl *[32]uint8, b *dfBlock, src []byte, enc bool, w *bitWriter) {
	var h bitWriter
	lm, dm := zlibTree(lf[:], 15, ll[:]), zlibTree(df[:], 15, dl[:])
	hl := zlibHeader(&h, ll[:], lm, dl[:], dm)
	h.align()
	var a bitReader
	same := false
	if enc {
		a = bitReader{b: src[:(b.hbit+b.hlen+7)>>3], pos: b.hbit}
		if b.hlen == hl {
			z := bitReader{b: h.out.b}
			same = true
			for k := 0; k < hl && same; k++ {
				same = a.get(1) == z.get(1)
			}
			a.pos = b.hbit
		}
	}
	if c.prob(&m.hdr, b2i(same)) == 0 {
		hl = int(c.num(&m.hlen, uint32(b.hlen)))
		if hl > 5000 {
			corrupt()
		}
		h = bitWriter{out: buf{b: h.out.b[:0]}}
		for range hl {
			v := uint32(0)
			if enc {
				v = a.get(1)
			}
			h.put(c.bits(1, v), 1)
		}
		h.align()
		z := bitReader{b: h.out.b}
		if hl == 0 || !d.readHeader(&z, ll, dl) || z.pos != hl {
			corrupt()
		}
	}
	if w != nil {
		z := bitReader{b: h.out.b}
		for k := hl; k > 0; {
			l := min(k, 16)
			w.put(z.get(l), l)
			k -= l
		}
	}
}

// writeTokens writes the tokens of a block, which produce the start of raw.
func writeTokens(w *bitWriter, tok []uint32, raw []byte, ll *[288]uint8, dl *[32]uint8) {
	var lc [288]uint16
	var dc [32]uint16
	huffCodes(lc[:], ll[:])
	huffCodes(dc[:], dl[:])
	at := 0
	for _, t := range tok {
		if t == 0 {
			x := raw[at]
			w.put(uint32(lc[x]), int(ll[x]))
			at++
			continue
		}
		s, ds := lenSym(t>>16), distSym(t&65535)
		w.put(uint32(lc[257+s]), int(ll[257+s]))
		w.put(t>>16-uint32(lenBase[s]), int(lenExtra[s]))
		w.put(uint32(dc[ds]), int(dl[ds]))
		w.put(t&65535-uint32(dstBase[ds]), int(dstExtra[ds]))
		at += int(t >> 16)
	}
	w.put(uint32(lc[256]), int(ll[256]))
}
