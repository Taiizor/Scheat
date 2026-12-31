package scheat

// LZ77 with context-coded tokens, in the tradition of LZMA: repeated distances,
// a 12-state history of token types, literals predicted from their context.
// Counterpart of c/src/lz.c.

import (
	"encoding/binary"
	"math/bits"
)

const (
	lenMin   = 2
	lenMax   = 273
	lenCount = lenMax - lenMin + 1
	psMax    = 4 // position classes (alignment)

	lzMemory = 284560 // sizeof(Lz) in the C code: part of the memory figure in the header
)

// lzBit is a lighter adaptive bit than prob, speed matters more here: a fast
// estimate in the low half, a slow one in the high half.
type lzBit uint32

const lzBitInit = 32768<<16 | 32768

func (q lzBit) p1() uint32 { return (uint32(q)&65535 + uint32(q)>>16) >> 1 } // stays well inside 1..65535
func (q lzBit) one() lzBit { return q + (^q&65535)>>4 + ^q>>23<<16 }
func (q lzBit) zero() lzBit {
	return q - (q&65535)>>4 - q>>23<<16
}

func (c *rc) encLz(p *lzBit, bit int) {
	q := *p
	bound := (c.rng >> 16) * uint64(q.p1())
	if bit != 0 {
		c.rng = bound
		*p = q.one()
	} else {
		c.low += bound
		c.rng -= bound
		if c.low < bound {
			c.carry()
		}
		*p = q.zero()
	}
	if c.rng < 1<<32 {
		c.flush32()
	}
}
func (c *rc) decLz(p *lzBit) int {
	q := *p
	bound := (c.rng >> 16) * uint64(q.p1())
	bit := 0
	if c.code < bound {
		c.rng = bound
		*p = q.one()
		bit = 1
	} else {
		c.code -= bound
		c.rng -= bound
		*p = q.zero()
	}
	if c.rng < 1<<32 {
		c.refill()
	}
	return bit
}

// price is the cost of a bit in 1/256 bit.
func (q lzBit) price(bit int) uint32 {
	p1 := q.p1()
	if bit == 0 {
		p1 = 65536 - p1
	}
	return costTab[min(p1>>4, 4095)] >> 8
}

type lenModel struct {
	choice, choice2 lzBit
	low, mid        [psMax][8]lzBit
	high            [256]lzBit
}
type lz struct {
	isMatch, isRep0Long           [16][psMax]lzBit // 12 states are used
	isRep, isRep0, isRep1, isRep2 [16]lzBit
	len, repLen                   lenModel
	slot                          [4][64]lzBit
	spec                          [14][32]lzBit
	align                         [16]lzBit
	lit                           [256][256]lzBit  // order 1
	matched                       [2][8][256]lzBit // right after a match
}

func fillLz(p []lzBit) {
	for i := range p {
		p[i] = lzBitInit
	}
}
func (l *lenModel) init() {
	l.choice, l.choice2 = lzBitInit, lzBitInit
	for i := range psMax {
		fillLz(l.low[i][:])
		fillLz(l.mid[i][:])
	}
	fillLz(l.high[:])
}
func newLz() *lz {
	m := &lz{}
	for i := range m.isMatch {
		fillLz(m.isMatch[i][:])
		fillLz(m.isRep0Long[i][:])
	}
	fillLz(m.isRep[:])
	fillLz(m.isRep0[:])
	fillLz(m.isRep1[:])
	fillLz(m.isRep2[:])
	m.len.init()
	m.repLen.init()
	for i := range m.slot {
		fillLz(m.slot[i][:])
	}
	for i := range m.spec {
		fillLz(m.spec[i][:])
	}
	fillLz(m.align[:])
	for i := range m.lit {
		fillLz(m.lit[i][:])
	}
	for i := range m.matched {
		for j := range m.matched[i] {
			fillLz(m.matched[i][j][:])
		}
	}
	return m
}

// lzHist is the coder's history: the last distances (minus 1) and the state.
type lzHist struct {
	rep   [4]uint32
	state int32
}

func stateLit(s int32) int32 {
	if s < 4 {
		return 0
	}
	if s < 10 {
		return s - 3
	}
	return s - 6
}
func stateMatch(s int32) int32 {
	if s < 7 {
		return 7
	}
	return 10
}
func stateRep(s int32) int32 {
	if s < 7 {
		return 8
	}
	return 11
}
func stateShort(s int32) int32 {
	if s < 7 {
		return 9
	}
	return 11
}

func distSlot(d uint32) int { // d: distance - 1
	if d < 4 {
		return int(d)
	}
	n := bits.Len32(d) - 1
	return n*2 + int(d>>(n-1)&1)
}

// ---------- decoder ----------

func (c *rc) decTree(p []lzBit, nbits int) int {
	r := 1
	rng, code := c.rng, c.code
	p = p[:1<<nbits]
	for range nbits {
		q := p[r]
		bound := (rng >> 16) * uint64(q.p1())
		if code < bound {
			rng = bound
			p[r] = q.one()
			r = r*2 + 1
		} else {
			code -= bound
			rng -= bound
			p[r] = q.zero()
			r = r * 2
		}
		if rng < 1<<32 {
			rng <<= 32
			code = code<<32 | uint64(c.next32())
		}
	}
	c.rng, c.code = rng, code
	return r - 1<<nbits
}
func (c *rc) decLen(m *lenModel, ps int) int { // length - lenMin
	if c.decLz(&m.choice) == 0 {
		return c.decTree(m.low[ps][:], 3)
	}
	if c.decLz(&m.choice2) == 0 {
		return 8 + c.decTree(m.mid[ps][:], 3)
	}
	return 16 + c.decTree(m.high[:], 8)
}
func (c *rc) decDist(m *lz, ln int) uint32 {
	slot := c.decTree(m.slot[min(ln-lenMin, 3)][:], 6)
	if slot < 4 {
		return uint32(slot)
	}
	extra := slot>>1 - 1
	v := uint32(2|slot&1) << extra
	if slot < 14 {
		return v | uint32(c.decTree(m.spec[slot][:], extra))
	}
	for b := extra - 1; b >= 4; b-- {
		v |= uint32(c.decBit(32768)) << b
	}
	return v | uint32(c.decTree(m.align[:], 4))
}

// decMatched decodes a literal right after a match: the byte at the old
// distance is a strong hint (it did not fit).
func (c *rc) decMatched(m *lz, c1, mb uint32) byte {
	r, same := 1, true
	for b := 7; b >= 0; b-- {
		hint := int(mb >> b & 1)
		p := &m.lit[c1&255][r&255]
		if same {
			p = &m.matched[hint][c1>>5&7][r&255]
		}
		bit := c.decLz(p)
		same = same && bit == hint
		r = r*2 + bit
	}
	return byte(r)
}

func lzDecode(c *rc, s []byte) {
	m := newLz()
	var h lzHist
	pmask := c.bit(32768, 0) * 3
	for pos := 0; pos < len(s); {
		ps, st := pos&pmask, h.state&15
		if c.decLz(&m.isMatch[st][ps&3]) == 0 {
			c1 := uint32(0)
			if pos > 0 {
				c1 = uint32(s[pos-1])
			}
			if st >= 7 {
				s[pos] = c.decMatched(m, c1, uint32(s[pos-int(h.rep[0])-1]))
			} else {
				s[pos] = byte(c.decTree(m.lit[c1&255][:], 8))
			}
			pos++
			h.state = stateLit(st)
			continue
		}
		ln := 0
		if c.decLz(&m.isRep[st]) == 0 {
			ln = lenMin + c.decLen(&m.len, ps)
			d := c.decDist(m, ln)
			h.rep = [4]uint32{d, h.rep[0], h.rep[1], h.rep[2]}
			h.state = stateMatch(st)
		} else if c.decLz(&m.isRep0[st]) == 0 {
			if c.decLz(&m.isRep0Long[st][ps&3]) == 0 {
				ln = 1
				h.state = stateShort(st)
			} else {
				ln = lenMin + c.decLen(&m.repLen, ps)
				h.state = stateRep(st)
			}
		} else {
			var d uint32
			if c.decLz(&m.isRep1[st]) == 0 {
				d = h.rep[1]
			} else {
				if c.decLz(&m.isRep2[st]) == 0 {
					d = h.rep[2]
				} else {
					d = h.rep[3]
					h.rep[3] = h.rep[2]
				}
				h.rep[2] = h.rep[1]
			}
			h.rep[1] = h.rep[0]
			h.rep[0] = d
			ln = lenMin + c.decLen(&m.repLen, ps)
			h.state = stateRep(st)
		}
		dist := uint64(h.rep[0]) + 1
		if dist > uint64(pos) || ln > len(s)-pos {
			corrupt()
		}
		from := pos - int(dist)
		if ln < 16 {
			for i := range ln {
				s[pos+i] = s[from+i]
			}
		} else {
			for i := 0; i < ln; { // source and copy may overlap: what is there grows with every step
				i += copy(s[pos+i:pos+ln], s[from:pos+i])
			}
		}
		pos += ln
	}
}

// ---------- match finder: hash chains (efforts 1-3), binary trees (4-5) ----------

type lzMatch struct{ len, dist uint32 } // dist: distance - 1

type finder struct {
	s                  []byte
	next               int      // next position to insert
	h3, h4, chain      []uint32 // positions + 1; 0: empty
	son                []uint32 // tree: two children per position
	shift, depth, nice int
}

const h3Bits = 14

func hash3(v uint32) uint32 { return v << 8 * 0x9E3779B1 >> (32 - h3Bits) }

func (f *finder) insert(to int) {
	n := min(to, len(f.s)-3)
	for i := f.next; i < n; i++ {
		v := le32(f.s[i:])
		a := v * 0x9E3779B1 >> (f.shift & 31)
		if f.chain != nil {
			f.chain[i] = f.h4[a]
		}
		f.h4[a] = uint32(i) + 1
		if f.h3 != nil {
			f.h3[hash3(v)] = uint32(i) + 1
		}
	}
	f.next = max(f.next, to)
}

// matchLen counts the equal bytes of a and b, at most n; both are long enough.
func matchLen(a, b []byte, n int) int {
	l := 0
	for ; l+8 <= n; l += 8 {
		if x := binary.LittleEndian.Uint64(a[l:]) ^ binary.LittleEndian.Uint64(b[l:]); x != 0 {
			return l + bits.TrailingZeros64(x)>>3
		}
	}
	for l < n && a[l] == b[l] {
		l++
	}
	return l
}

type matchList [lenCount]lzMatch

// treeStep makes position i the root of the binary tree for its hash value, which
// is sorted by the bytes that follow the positions. On the way down the tree is
// split into the smaller and the larger ones, and the matches found are the most
// recent ones of increasing length. If out is nil, i is only inserted. It returns
// the number of matches.
func (f *finder) treeStep(i, best int, out *matchList, n int) int {
	s, son := f.s, f.son
	left := len(s) - i
	if left < 4 {
		return n
	}
	t := s[i:]
	limit := min(left, f.nice)
	v := le32(t)
	a := v * 0x9E3779B1 >> (f.shift & 31)
	cur := int(f.h4[a])
	f.h4[a] = uint32(i) + 1
	if f.h3 != nil {
		f.h3[hash3(v)] = uint32(i) + 1
	}
	lo, hi, l0, l1 := 2*i, 2*i+1, 0, 0 // l0, l1: bytes in common with the neighbours
	for k := f.depth; cur != 0 && k > 0; k-- {
		b, pair, l := s[cur-1:], 2*(cur-1), min(l0, l1)
		l += matchLen(b[l:], t[l:], limit-l)
		if out != nil && l > best {
			best = l
			if l == limit {
				l = matchLen(b, t, min(left, lenMax))
			}
			out[n] = lzMatch{uint32(l), uint32(i - cur)}
			n++
			l = best
		}
		if l == limit { // as good as equal: takes its place
			son[lo], son[hi] = son[pair], son[pair+1]
			return n
		}
		if b[l] < t[l] {
			son[lo] = uint32(cur)
			lo, l0 = pair+1, l
			cur = int(son[lo])
		} else {
			son[hi] = uint32(cur)
			hi, l1 = pair, l
			cur = int(son[hi])
		}
	}
	son[lo], son[hi] = 0, 0
	return n
}

// find lists all matches at i worth knowing, by increasing length, and returns
// their number. With trees, it must be called only once per position.
func (f *finder) find(i int, out *matchList) int {
	if f.son != nil {
		for ; f.next < i; f.next++ {
			f.treeStep(f.next, 0, nil, 0)
		}
	} else {
		f.insert(i)
	}
	s := f.s
	left := len(s) - i
	if left < 4 {
		return 0
	}
	cur := s[i:]
	limit := min(left, lenMax)
	best, n := 2, 0
	v := le32(cur)
	if f.h3 != nil {
		p := int(f.h3[hash3(v)])
		if p != 0 && i-(p-1) <= 1<<16 {
			if l := matchLen(s[p-1:], cur, limit); l > best {
				best = l
				out[n] = lzMatch{uint32(l), uint32(i - p)}
				n++
			}
		}
	}
	if f.son != nil {
		f.next = i + 1
		return f.treeStep(i, best, out, n)
	}
	p := int(f.h4[v*0x9E3779B1>>(f.shift&31)])
	for k := f.depth; p != 0 && k > 0; k-- {
		if best < limit && s[p-1+best] == cur[best] {
			if l := matchLen(s[p-1:], cur, limit); l > best {
				best = l
				out[n] = lzMatch{uint32(l), uint32(i - p)}
				n++
				if l >= f.nice {
					break
				}
			}
		}
		if f.chain == nil {
			break
		}
		p = int(f.chain[p-1])
	}
	return n
}

// ---------- encoder: tokens ----------

type lzEncoder struct {
	c     *rc
	m     *lz
	s     []byte
	pos   int
	pmask int
	h     lzHist
	f     finder
}

func (c *rc) encTree(p []lzBit, nbits, v int) {
	r := 1
	for b := nbits - 1; b >= 0; b-- {
		bit := v >> b & 1
		c.encLz(&p[r], bit)
		r = r*2 + bit
	}
}
func (c *rc) encLen(m *lenModel, ps, v int) { // v: length - lenMin
	c.encLz(&m.choice, b2i(v >= 8))
	if v < 8 {
		c.encTree(m.low[ps][:], 3, v)
		return
	}
	c.encLz(&m.choice2, b2i(v >= 16))
	if v < 16 {
		c.encTree(m.mid[ps][:], 3, v-8)
		return
	}
	c.encTree(m.high[:], 8, v-16)
}
func (c *rc) encDist(m *lz, ln int, d uint32) {
	slot := distSlot(d)
	c.encTree(m.slot[min(ln-lenMin, 3)][:], 6, slot)
	if slot < 4 {
		return
	}
	extra := slot>>1 - 1
	if slot < 14 {
		c.encTree(m.spec[slot][:], extra, int(d&(1<<extra-1)))
		return
	}
	for b := extra - 1; b >= 4; b-- {
		c.encBit(32768, int(d>>b&1))
	}
	c.encTree(m.align[:], 4, int(d&15))
}

func (x *lzEncoder) putLit() {
	s, p, c, m := x.s, x.pos, x.c, x.m
	st := x.h.state & 15
	c.encLz(&m.isMatch[st][p&x.pmask&3], 0)
	c1, v := uint32(0), int(s[p])
	if p > 0 {
		c1 = uint32(s[p-1])
	}
	lit := &m.lit[c1&255]
	r, b := 1, 7
	if st >= 7 {
		mb := int(s[p-int(x.h.rep[0])-1])
		for ; b >= 0; b-- { // as long as the literal agrees with the byte at the old distance
			hint, bit := mb>>b&1, v>>b&1
			c.encLz(&m.matched[hint][c1>>5&7][r&255], bit)
			r = r*2 + bit
			if bit != hint {
				b--
				break
			}
		}
	}
	for ; b >= 0; b-- {
		bit := v >> b & 1
		c.encLz(&lit[r&255], bit)
		r = r*2 + bit
	}
	x.h.state = stateLit(st)
	x.pos++
}

// putMatch writes a match. r: 0..3 repeated distance, 4: new distance d.
func (x *lzEncoder) putMatch(r int32, ln, d uint32) {
	c, m, h := x.c, x.m, &x.h
	st, ps := h.state&15, x.pos&x.pmask&3
	c.encLz(&m.isMatch[st][ps], 1)
	c.encLz(&m.isRep[st], b2i(r < 4))
	if r == 4 {
		c.encLen(&m.len, ps, int(ln)-lenMin)
		c.encDist(m, int(ln), d)
		h.rep = [4]uint32{d, h.rep[0], h.rep[1], h.rep[2]}
		h.state = stateMatch(st)
	} else {
		c.encLz(&m.isRep0[st], b2i(r > 0))
		if r == 0 {
			c.encLz(&m.isRep0Long[st][ps], b2i(ln > 1))
			if ln == 1 {
				h.state = stateShort(st)
				x.pos++
				return
			}
		} else {
			c.encLz(&m.isRep1[st], b2i(r > 1))
			if r > 1 {
				c.encLz(&m.isRep2[st], b2i(r > 2))
			}
			t := h.rep[r]
			for i := r; i > 0; i-- {
				h.rep[i] = h.rep[i-1]
			}
			h.rep[0] = t
		}
		c.encLen(&m.repLen, ps, int(ln)-lenMin)
		h.state = stateRep(st)
	}
	x.pos += int(ln)
}

// ---------- greedy / lazy parsing (efforts 1-3) ----------

func (x *lzEncoder) bestRep(i int) (best uint32, r int32) {
	limit := min(len(x.s)-i, lenMax)
	for k, d := range x.h.rep {
		from := i - int(d) - 1
		if from < 0 || x.s[from] != x.s[i] {
			continue
		}
		if l := uint32(matchLen(x.s[from:], x.s[i:], limit)); l >= 2 && l > best {
			best, r = l, int32(k)
		}
	}
	return best, r
}
func farTooShort(ln, d uint32) bool { return (ln == 3 && d >= 1<<12) || (ln == 4 && d >= 1<<19) }

// longest returns the longest match at i, of length 0 if there is none.
func (f *finder) longest(i int, m *matchList) lzMatch {
	if k := f.find(i, m); k > 0 {
		return m[k-1]
	}
	return lzMatch{}
}

func (x *lzEncoder) parseFast(lazy bool) {
	var list matchList
	var ahead lzMatch // the match at known
	known := -1
	misses := uint32(0)
	n := len(x.s)
	for x.pos < n {
		m := ahead
		if known != x.pos {
			m = x.f.longest(x.pos, &list)
		}
		rl, r := x.bestRep(x.pos)
		ln, d := m.len, m.dist
		if ln != 0 && farTooShort(ln, d) {
			ln = 0
		}
		if rl != 0 && (rl+1 >= ln || (rl+2 >= ln && d >= 512) || (rl+3 >= ln && d >= 32768)) {
			x.putMatch(r, rl, 0)
			misses = 0
			continue
		}
		if ln == 0 {
			// incompressible data: look less and less often
			run := min(1+misses>>6, 16)
			misses++
			for ; run > 0 && x.pos < n; run-- {
				x.putLit()
			}
			continue
		}
		misses = 0
		if lazy && ln < uint32(x.f.nice) && x.pos+1 < n {
			known = x.pos + 1
			ahead = x.f.longest(known, &list)
			rl2, _ := x.bestRep(known)
			ln2, d2 := ahead.len, ahead.dist
			if rl2+1 > ln || ln2 > ln+1 || (ln2 > ln && d2 <= d*2) || (ln2 == ln && d2 < d>>7) {
				x.putLit()
				continue
			}
		}
		x.putMatch(4, ln, d)
	}
}

// ---------- optimal parsing (efforts 4-5): cheapest path through the next tokens ----------

const (
	optMax       = 4096
	priceRefresh = 2048
)

type lzNode struct {
	cost, prev, len, dist uint32
	rep                   int32 // -1: literal, 0..3: repeated distance, 4: new distance
	h                     lzHist
}
type lzPrices struct {
	len   [2][psMax][lenCount]uint32
	slot  [4][64]uint32
	align [16]uint32
	spec  [14][32]uint32
}

func treePrice(p []lzBit, nbits, v int) uint32 {
	r, t := 1, uint32(0)
	for b := nbits - 1; b >= 0; b-- {
		bit := v >> b & 1
		t += p[r].price(bit)
		r = r*2 + bit
	}
	return t
}
func (x *lzEncoder) fillPrices(p *lzPrices) {
	m := x.m
	for k, l := range [2]*lenModel{&m.len, &m.repLen} {
		c0, c1 := l.choice.price(0), l.choice.price(1)
		c10, c11 := c1+l.choice2.price(0), c1+l.choice2.price(1)
		for ps := 0; ps <= x.pmask; ps++ {
			t := &p.len[k][ps]
			for v := range 8 {
				t[v] = c0 + treePrice(l.low[ps][:], 3, v)
				t[v+8] = c10 + treePrice(l.mid[ps][:], 3, v)
			}
			for v := 16; v < lenCount; v++ {
				if ps != 0 {
					t[v] = p.len[k][0][v]
				} else {
					t[v] = c11 + treePrice(l.high[:], 8, v-16)
				}
			}
		}
	}
	for k := range 4 {
		for v := range 64 {
			p.slot[k][v] = treePrice(m.slot[k][:], 6, v)
			if v >= 14 {
				p.slot[k][v] += uint32(v>>1-5) * 256
			}
		}
	}
	for v := range 16 {
		p.align[v] = treePrice(m.align[:], 4, v)
	}
	for k := 4; k < 14; k++ {
		for v := range 1 << (k>>1 - 1) {
			p.spec[k][v] = treePrice(m.spec[k][:], k>>1-1, v)
		}
	}
}
func (x *lzEncoder) litPrice(i int, h *lzHist) uint32 {
	s, m := x.s, x.m
	c1, v := uint32(0), int(s[i])
	if i > 0 {
		c1 = uint32(s[i-1])
	}
	lit := &m.lit[c1&255]
	r, t, b := 1, uint32(0), 7
	if h.state >= 7 {
		mb := int(s[i-int(h.rep[0])-1])
		for ; b >= 0; b-- {
			hint, bit := mb>>b&1, v>>b&1
			t += m.matched[hint][c1>>5&7][r&255].price(bit)
			r = r*2 + bit
			if bit != hint {
				b--
				break
			}
		}
	}
	for ; b >= 0; b-- {
		bit := v >> b & 1
		t += lit[r&255].price(bit)
		r = r*2 + bit
	}
	return t
}

// lzPath is the state of the search: o[0..last] are reachable positions.
type lzPath struct {
	o    []lzNode
	last uint32
}

func (y *lzPath) reach(to uint32) {
	for y.last < to {
		y.last++
		y.o[y.last].cost = 1<<32 - 1
	}
}
func (y *lzPath) relax(from, to, cost, ln, dist uint32, rep int32) {
	y.reach(to)
	if q := &y.o[to]; cost < q.cost {
		q.cost, q.prev, q.len, q.dist, q.rep = cost, from, ln, dist, rep
	}
}

// arrive computes the history after the best way to get to q.
func (q *lzNode) arrive(o []lzNode) {
	f := &o[q.prev].h
	q.h = *f
	switch {
	case q.rep < 0:
		q.h.state = stateLit(f.state)
	case q.rep == 4:
		q.h.rep = [4]uint32{q.dist, f.rep[0], f.rep[1], f.rep[2]}
		q.h.state = stateMatch(f.state)
	case q.len == 1:
		q.h.state = stateShort(f.state)
	default:
		for i := q.rep & 3; i > 0; i-- {
			q.h.rep[i] = f.rep[i-1]
		}
		q.h.rep[0] = f.rep[q.rep&3]
		q.h.state = stateRep(f.state)
	}
}

func (x *lzEncoder) parseOptimal() {
	y := &lzPath{o: make([]lzNode, optMax+lenMax+1)}
	pr := &lzPrices{}
	path := make([]uint32, optMax+lenMax+1)
	n, refresh := len(x.s), 0
	for x.pos < n {
		if x.pos >= refresh {
			x.fillPrices(pr)
			refresh = x.pos + priceRefresh
		}
		y.last = 0
		y.o[0].cost = 0
		y.o[0].h = x.h
		cur := x.search(y, pr)
		np := 0
		for t := cur; t != 0; t = y.o[t].prev {
			path[np] = t
			np++
		}
		for np--; np >= 0; np-- {
			q := &y.o[path[np]]
			if q.rep < 0 {
				x.putLit()
			} else {
				x.putMatch(q.rep, q.len, q.dist)
			}
		}
	}
}

// search fills y with the cheapest ways to code what follows, and returns the
// place where the path to be taken ends.
func (x *lzEncoder) search(y *lzPath, pr *lzPrices) uint32 {
	var m matchList
	z, s, o, base := x.m, x.s, y.o, x.pos
	n, nice := len(s), uint32(x.f.nice)
	for cur := uint32(0); ; cur++ {
		q := &o[cur]
		if cur != 0 {
			q.arrive(o)
		}
		i := base + int(cur)
		if (cur != 0 && cur == y.last && cur >= 64) || cur >= optMax || i >= n {
			return cur
		}
		st, ps := q.h.state&15, i&x.pmask&3
		left := min(n-i, lenMax)
		k := x.f.find(i, &m)

		if k > 0 && m[k-1].len >= nice { // long match: take it and stop looking
			y.relax(cur, cur+m[k-1].len, 0, m[k-1].len, m[k-1].dist, 4)
			return cur + m[k-1].len
		}
		pm := q.cost + z.isMatch[st][ps].price(1)
		prep, pnew := pm+z.isRep[st].price(1), pm+z.isRep[st].price(0)
		y.relax(cur, cur+1, q.cost+z.isMatch[st][ps].price(0)+x.litPrice(i, &q.h), 1, 0, -1)
		for r, rep := range q.h.rep {
			from := i - int(rep) - 1
			if from < 0 || s[from] != s[i] {
				continue
			}
			p := prep + z.isRep0[st].price(b2i(r > 0))
			if r == 0 {
				y.relax(cur, cur+1, p+z.isRep0Long[st][ps].price(0), 1, 0, 0)
				p += z.isRep0Long[st][ps].price(1)
			} else {
				p += z.isRep1[st].price(b2i(r > 1))
				if r > 1 {
					p += z.isRep2[st].price(b2i(r > 2))
				}
			}
			l := uint32(matchLen(s[from:], s[i:], left))
			if l >= nice { // long enough: take it and stop looking
				y.relax(cur, cur+l, 0, l, 0, int32(r))
				return cur + l
			}
			if l < 2 {
				continue
			}
			y.reach(cur + l)
			to, prices := o[cur:cur+l+1], pr.len[1][ps][:l-1]
			for j := range prices { // length j + 2
				cost := p + prices[j]
				if t := &to[j+2]; cost < t.cost {
					t.cost, t.prev, t.len, t.dist, t.rep = cost, cur, uint32(j)+2, 0, int32(r)
				}
			}
		}
		j := uint32(3)
		for _, a := range m[:k] {
			if j > a.len {
				continue
			}
			y.reach(cur + a.len)
			slot, d := distSlot(a.dist), a.dist
			tail := pnew
			if slot >= 14 {
				tail += pr.align[d&15]
			} else if slot >= 4 {
				tail += pr.spec[slot][d&(1<<(slot>>1-1)-1)&31]
			}
			prices, to := &pr.len[0][ps], o[cur:cur+a.len+1]
			for ; int(j) < len(to); j++ {
				cost := tail + prices[j-lenMin] + pr.slot[min(j-lenMin, 3)][slot&63]
				if t := &to[j]; cost < t.cost {
					t.cost, t.prev, t.len, t.dist, t.rep = cost, cur, j, d, 4
				}
			}
		}
	}
}

// lzEncode compresses s; effort 1..5 only affects the encoder.
func lzEncode(c *rc, s []byte, effort int) {
	cfg := [6]struct {
		depth, nice, bits int
		h3, lazy, opt     bool
	}{
		{1, 32, 16, false, false, false}, {1, 32, 16, false, false, false}, {6, 48, 17, true, true, false},
		{32, 96, 18, true, true, false}, {12, 64, 19, true, false, true}, {48, 200, 20, true, false, true},
	}[effort]
	n := len(s)
	text, step, seen := 0, n/4096+1, 0
	for i := 0; i < n; i += step {
		if b := s[i]; (b >= 32 && b < 127) || b == 10 || b == 13 || b == 9 {
			text++
		}
		seen++
	}
	x := &lzEncoder{c: c, m: newLz(), s: s}
	if text*10 < seen*8 {
		x.pmask = 3 // binary data is often aligned to 4 bytes
	}
	c.bit(32768, b2i(x.pmask != 0))
	b := cfg.bits
	for b > 10 && 1<<(b-1) > n {
		b--
	}
	x.f = finder{s: s, shift: 32 - b, depth: cfg.depth, nice: cfg.nice, h4: make([]uint32, 1<<b)}
	if cfg.h3 {
		x.f.h3 = make([]uint32, 1<<h3Bits)
	}
	if cfg.opt {
		x.f.son = make([]uint32, 2*n+2)
	} else if cfg.depth > 1 {
		x.f.chain = make([]uint32, n+1)
	}
	if cfg.opt {
		x.parseOptimal()
	} else {
		x.parseFast(cfg.lazy)
	}
}
