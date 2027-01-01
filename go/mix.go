package scheat

// Context mixing: many small models predict each bit, a gated linear network
// weighs them, an arithmetic coder turns the result into output.
// Follows the ideas of Matt Mahoney's PAQ family.
// Counterpart of c/src/mix.c and mix_code.inc.
//
// Parameter of a segment: 0 text, 1 binary, 2..16383 records of that many
// bytes, pixPar(row, class) for 8-bit pixels, or parX86 and parARM64 for machine
// code without its addresses.
//
// Two representations differ from the C code to suit the Go compiler; the
// numbers they stand for are the same:
//   - a slot (probability, history, count) is one uint32 instead of a struct,
//   - mixer weights are stored with wMax added, which makes them non-negative
//     and lets train update two of them with one 64-bit multiplication.

const (
	mixCtx   = 14 // contexts of the largest set
	mixIn    = 32 // mixer inputs, at most
	matchMin = 6
	wMax     = 1 << 19 // 8.0; keeps w * x inside 32 bits

	// sizeof(Mix) in the C code (gcc, clang; x86-64, arm64). It is part of the
	// memory figure in the frame header and therefore of the format.
	mixStruct = 14445920
	// What skipping needs in addition.
	sureStruct = 394656

	sureMin  = 65000 // of 65536: from here on, the one decision is taken,
	sureGate = 52000 // and below this, not even considered
)

// Slot: bits 0-15 P(1), 16-23 the last 7 bits (with a leading one), 24-31 count.
const slotInit = 1<<16 | 32768

// bucket holds a binary tree of 4 bits: [0] is the check value, [1..15] are slots.
type bucket [16]uint32

type weights [mixIn]uint32 // 16 fraction bits, plus wMax

// sureModel: is the next byte the one after the last match? Answered before the
// contexts are looked at, and if the answer is almost certain, this one decision
// replaces the eight for the bits (since version 1.5).
type sureModel struct {
	byLength               [30][16]uint16 // length of the match, the last four guesses
	byLast, byFour, byWord [65536]uint16  // the byte, and what comes before it
	w                      [30][4]int32
}

// sureGuess is an estimate, and what it is made of.
type sureGuess struct {
	p int32
	n int // probabilities in use: 0 (no guess), 1 (below the gate) or 4
	w *[4]int32
	x [4]int32
	q [4]*uint16
}

func (m *sureModel) init() {
	for i := range m.byLength {
		for k := range m.byLength[i] {
			m.byLength[i][k] = 62000
			if i < 8 {
				m.byLength[i][k] = 50000
			}
		}
		m.w[i] = [4]int32{20000, 20000, 20000, 20000}
	}
	for i := range m.byLast {
		m.byLast[i], m.byFour[i], m.byWord[i] = 57000, 57000, 57000
	}
}

// guess estimates whether ch comes next. ln: length of the match; hist: the last guesses.
func (m *sureModel) guess(g *sureGuess, ln int, hist, c4, word, ch uint32) {
	k := ln
	switch {
	case ln < 16:
	case ln < 32:
		k = 16 + (ln-16)/4
	case ln < 256:
		k = 20 + ln/32
	case ln < 1024:
		k = 28
	default:
		k = 29
	}
	g.q[0] = &m.byLength[k][hist&15]
	g.p, g.n = 1, 1
	if *g.q[0] < sureGate {
		return
	}
	g.n, g.w = 4, &m.w[k]
	key := (ch + 256) * 0x2F0B4C47
	g.q[1] = &m.byLast[uint16(c4<<8|ch)]
	g.q[2] = &m.byFour[uint16((c4*0x9E3779B1^key)>>16)]
	g.q[3] = &m.byWord[uint16(((word+c4&255)*0x85EBCA6B^key)>>16)]
	d := int32(0)
	for i, q := range g.q {
		g.x[i] = stretch16(*q)
		d += g.x[i] * g.w[i]
	}
	g.p = min(max(squash14(d>>10), 1), 65520)
}
func (g *sureGuess) learn(yes bool) {
	y := int32(0)
	if yes {
		y = 65535
	}
	*g.q[0] += uint16((y - int32(*g.q[0])) >> 6)
	if g.n == 1 {
		return
	}
	e := (y - g.p) * 12 >> 10
	for i := range g.w {
		g.w[i] = min(max(g.w[i]+(g.x[i]*e+8192)>>14, -(1<<17)), 1<<17)
	}
	for _, q := range g.q[1:] {
		*q += uint16((y - int32(*q)) >> 5)
	}
}

type mix struct {
	// mixer weights, selected by different aspects of the context
	wC0, wState       [4][256]weights
	wC1, wCol, wPix   [2048]weights
	wFinal            [4][1024][4]int32
	apm1, apm2        [65536][32]int32 // 22-bit probabilities; 25 are used
	order0            [256]uint32
	ir                [4]rls
	ierr              [pixErr]uint16
	ind               [4][mixCtx + 1][1024]uint16 // [kind of data][context][history << 2 | count class]
	mmP               [64]uint16
	tab               []bucket // one part per context
	mm                []uint32
	line, line2, mptr int
	tabMask           uint32
	word, prev, prev2 uint32
	seen              uint32
	mmShift, mlen     int
	full              int
	skip              bool // see sureModel
	sure              sureModel
	mhist             uint32 // the last eight guesses of the match; 0: there is none
	touch             int32  // meaningless
}

var (
	slotRate   [256]int32
	confidence [256]uint8
	countClass [256]uint8
)

func mixTables() {
	for i := range 256 {
		slotRate[i] = int32(max(655360/uint32(10*i+16), 409)) // 65536 / (n + 1.6)
		confidence[i] = uint8(min(i, 4))
		switch {
		case i < 8:
			countClass[i] = 0
		case i < 16:
			countClass[i] = 1
		case i < 40:
			countClass[i] = 2
		default:
			countClass[i] = 3
		}
	}
}

// mixContexts: contexts per context set, 0 (light), 1 or 2 (maximum).
var mixContexts = [3]int{6, 10, 14}

func tableBuckets(size uint64, tabBits int) uint64 {
	n := uint64(1) << 10
	for n < size/2 && n < 1<<tabBits {
		n *= 2
	}
	return n
}
func matchBits(size uint64) int {
	b := 12
	for b < 22 && uint64(1)<<b < 2*size {
		b++
	}
	return b
}

// mixMemory is the size of a model as recorded in frame headers.
func mixMemory(size uint64, full, tabBits int, skip bool) uint64 {
	extra := uint64(0)
	if skip {
		extra = sureStruct
	}
	return mixStruct + extra + tableBuckets(size, tabBits)*64*uint64(mixContexts[full]) + 4<<matchBits(size)
}

// newMix makes a model. size: total input it will see; full: context set.
func newMix(size, full, tabBits int, skip bool) *mix {
	n := int(tableBuckets(uint64(size), tabBits))
	mb := matchBits(uint64(size))
	m := &mix{full: full, skip: skip, tabMask: uint32(n - 1), mmShift: 64 - mb}
	m.tab = make([]bucket, n*mixContexts[full])
	m.mm = make([]uint32, 1<<mb)
	for i := range m.order0 {
		m.order0[i] = slotInit
	}
	for h := range 256 { // start: share of ones in the history
		ln, ones := 0, 0
		for h>>(ln+1) != 0 {
			ones += h >> ln & 1
			ln++
		}
		v := uint16(65535 * (10*ones + 4) / (10*ln + 8))
		for k := range m.ind {
			for i := range m.ind[k] {
				for q := range 4 {
					m.ind[k][i][h<<2|q] = v
				}
			}
		}
	}
	for i := range m.mmP {
		m.mmP[i] = uint16(65535 - 20000/(i+1))
		if skip && i > 40 {
			m.mmP[i] = 50000
		}
	}
	m.sure.init()
	// the inputs are numbered: two per context, order 0 (two), match, bias
	var w weights
	for i := range w {
		w[i] = wMax + [3]uint32{13107, 9830, 7864}[full]
	}
	w[2*mixContexts[full]+3] = wMax
	for k := range m.wC0 {
		fillWeights(m.wC0[k][:], &w)
		fillWeights(m.wState[k][:], &w)
	}
	fillWeights(m.wC1[:], &w)
	fillWeights(m.wCol[:], &w)
	fillWeights(m.wPix[:], &w)
	f := int32(21845)
	if full == 0 {
		f = 32768
	}
	for k := range m.wFinal {
		for i := range m.wFinal[k] {
			m.wFinal[k][i] = [4]int32{f, f, f, 0}
		}
	}
	var row [32]int32
	for j := range 25 {
		row[j] = squash14(int32(j-12)*16384) << 6
	}
	for i := range m.apm1 { // (one big assignment is miscompiled by Go 1.27 for s390x)
		m.apm1[i], m.apm2[i] = row, row
	}
	return m
}

func fillWeights(s []weights, w *weights) {
	for i := range s {
		s[i] = *w
	}
}

// copyFrom makes m an exact copy of w, reusing the memory of m if it has any.
func (m *mix) copyFrom(w *mix) {
	tab, mm := m.tab, m.mm
	*m = *w
	if tab == nil {
		tab, mm = make([]bucket, len(w.tab)), make([]uint32, len(w.mm))
	}
	copy(tab, w.tab)
	copy(mm, w.mm)
	m.tab, m.mm = tab, mm
}

// findBucket returns the bucket for the hash h; chk0 is t[x][0], loaded beforehand.
func findBucket(t []bucket, x, chk0, h uint32) *bucket {
	chk := h*0x85EBCA6B>>16 | 1
	a := &t[x]
	if chk0 == chk {
		return a
	}
	b := &t[x^1]
	if b[0] == chk {
		return b
	}
	if chk0 != 0 && (b[0] == 0 || b[1]>>24 < a[1]>>24) { // evict the less used one
		a = b
	}
	*a = bucket{chk, slotInit, slotInit, slotInit, slotInit, slotInit, slotInit, slotInit,
		slotInit, slotInit, slotInit, slotInit, slotInit, slotInit, slotInit, slotInit}
	return a
}

func slotUpdate(q uint32, bit uint32) uint32 {
	n := q >> 24
	p := int32(q & 65535)
	t := -int32(bit) & 65535
	p += (t - p) * slotRate[n] >> 16
	h := q>>15&510 | bit
	h = h&127 | (h>>1|h)&128 // beyond 255: drop the oldest bit, keep the leading one
	if n < 255 {
		n++
	}
	return uint32(p)&65535 | h<<16 | n<<24
}

// dot2 and dot3 compute sum(w[i] * x[i] >> 10) for two or three weight sets.
// The stored weights are too large by wMax, the products by 2^19 * x, the
// shifted products by exactly 512 * x.
func dot2(wa, wc *weights, x *[mixIn]int32, n int) (int32, int32) {
	var a, c, t int64
	for i := 0; i < n && i < mixIn-1; i += 2 {
		x0, x1 := int64(x[i]), int64(x[i+1])
		a += int64(wa[i]) * x0 >> 10
		c += int64(wc[i]) * x0 >> 10
		a += int64(wa[i+1]) * x1 >> 10
		c += int64(wc[i+1]) * x1 >> 10
		t += x0 + x1
	}
	t *= 512
	return int32(a - t), int32(c - t)
}
func dot3(wa, wb, wc *weights, x *[mixIn]int32, n int) (int32, int32, int32) {
	var a, b, c, t int64
	for i := 0; i < n && i < mixIn-1; i += 2 {
		x0, x1 := int64(x[i]), int64(x[i+1])
		a += int64(wa[i]) * x0 >> 10
		b += int64(wb[i]) * x0 >> 10
		c += int64(wc[i]) * x0 >> 10
		a += int64(wa[i+1]) * x1 >> 10
		b += int64(wb[i+1]) * x1 >> 10
		c += int64(wc[i+1]) * x1 >> 10
		t += x0 + x1
	}
	t *= 512
	return int32(a - t), int32(b - t), int32(c - t)
}

// train adds (x[i] * e + 8192) >> 14 to every weight and limits it to +-wMax.
//
// xx[i] holds two neighbouring inputs as x0 + x1 * 2^32, so that one product
// gives both changes. |x * e| < 2^30, hence adding 2^30 to each half keeps them
// apart; the shift turns that into 2^16, which is subtracted again.
func train(w *weights, xx *[mixIn / 2]uint64, e int32, n int) {
	const (
		ones = 1<<32 + 1
		add  = (1<<30 + 8192) * ones
		mask = 0x3ffff * ones
		sub  = 1 << 16 * ones
		high = 0xfff00000 * ones
	)
	ee, over := uint64(int64(e)), uint64(0)
	for i := 0; i < n && i < mixIn-1; i += 2 {
		v := uint64(w[i]) | uint64(w[i+1])<<32
		v += (xx[uint(i)/2]*ee+add)>>14&mask - sub
		over |= v
		w[i], w[i+1] = uint32(v), uint32(v>>32)
	}
	if over&high != 0 {
		clampWeights(w, n)
	}
}

// clampWeights limits the weights after an update in which one may have left
// the range 0..2*wMax. If the lower one of a pair became negative, it has
// borrowed one from the upper one.
func clampWeights(w *weights, n int) {
	for i := 0; i < n && i < mixIn-1; i += 2 {
		a, b := int32(w[i]), int32(w[i+1])
		if a < 0 {
			b++
		}
		w[i], w[i+1] = uint32(min(max(a, 0), 2*wMax)), uint32(min(max(b, 0), 2*wMax))
	}
}

func clampW2(v int64) int32 { return int32(min(max(v, -(1<<18)), 1<<18)) }

// logisticBit: if prediction errors followed a logistic distribution around
// pd, the probability that the next bit is 1, given that the value lies in
// [v, v + 2 * half).
func logisticBit(v, half, pd32, slope int32) uint16 {
	a, z := int32(0), int32(65536)
	if v != 0 {
		a = logisticEdge(v, pd32, slope)
	}
	m := logisticEdge(v+half, pd32, slope)
	if v+2*half <= 255 {
		z = logisticEdge(v+2*half, pd32, slope)
	}
	p := uint32(int64((z-m)*2+1) * 65535 / int64((z-a)*2+3))
	return uint16(min(p, 65535))
}
func logisticEdge(x, pd32, slope int32) int32 {
	v := int64(x*32-16-pd32) * int64(slope) >> 8
	return squash14(int32(min(max(v, -sqMax), sqMax)))
}

const golden64 = 0x9E3779B97F4A7C15

// order hashes the last n bytes.
func order(c8 uint64, n uint) uint32 {
	return uint32(((c8&(1<<(8*n)-1))+1)*golden64>>32) + uint32(n) // n = 8: the mask is all ones
}

// mixRun is what one call of mix.code works with.
type mixRun struct {
	m             *mix
	s             []byte
	mode, na      int
	row, bpp, lim int // lim: start of the image
	off           *pixOffsets
	c8            uint64
	word          uint32
	prev, prev2   uint32
	line, line2   int
	col, near     uint32 // selectors of the network and of the first probability map
	x86           x86Parser
	arm           *armState
	par           uint32
	ir            *rls
	pd            float64
	pd32, slope   int32
	h             [16]uint32
}

// contexts computes the context hashes for the byte at pos.
func (r *mixRun) contexts(pos int) {
	s, h, c8, full := r.s, &r.h, r.c8, r.m.full
	c4 := uint32(c8)
	c1 := c4 & 255
	r.near = c1
	switch r.mode {
	case 4:
		if r.arm != nil {
			r.col, r.near = r.arm.contexts(h, full, c4, (uint32(pos)-r.par)&3)
		} else {
			r.col = r.x86.contexts(h, full, c8)
			r.near = r.col
		}
	case 0:
		wh := r.word * 0x2F0B4C47
		lc := pos - r.line
		u := r.line2 + lc // same column, previous line
		var up, up1 uint32
		if lc < 4096 {
			if u < r.line {
				up = uint32(s[u])
			}
			if u+1 < r.line {
				up1 = uint32(s[u+1])
			}
		}
		lc = min(lc, 255)
		table := (up<<8|c1)*0x5BD1E995 + uint32(lc)*0x2C9277B5 + 9
		switch full {
		case 2:
			for i := range 6 {
				h[i] = order(c8, uint(i)+1)
			}
			h[6] = wh + c1*0x3D4D51CB + 77
			h[7] = wh ^ (r.prev*0x5BD1E995 + 991)
			h[8] = wh ^ (r.prev2*0x6F4F2A35 + 1777)
			h[9] = table
			h[10] = order(c8, 8)
			h[11] = (wh ^ (r.prev*0x5BD1E995 + 313)) + r.prev2*0x2C9277B5
			h[12] = (c4&0xffff00)*0x2F0B4C47 + 1
			h[13] = (up<<16|up1<<8|c1)*0x3D4D51CB + (c4>>8&255)*0x5BD1E995 + 21
		case 1:
			h[0], h[1], h[2], h[3], h[4] = order(c8, 1), order(c8, 2), order(c8, 3), order(c8, 4), order(c8, 6)
			h[5] = wh ^ (r.prev2*0x6F4F2A35 + 1777)
			h[6] = wh + c1*0x3D4D51CB + 77
			h[7] = wh ^ (r.prev*0x5BD1E995 + 991)
			h[8] = table
		default:
			h[0], h[1], h[2], h[3] = order(c8, 2), order(c8, 3), order(c8, 4), order(c8, 6)
			h[4] = wh ^ (r.prev*0x5BD1E995 + 991)
			h[5] = table
		}
	case 1:
		x0, x2 := (c4&0xffff00)*0x2F0B4C47+1, (c4&0xf0f0f0f0)*0x5BD1E995+3
		if full == 0 {
			h[0], h[1], h[2], h[3] = order(c8, 1), order(c8, 2), order(c8, 3), order(c8, 4)
			h[4], h[5] = x0, x2
			break
		}
		for i := range 6 {
			h[i] = order(c8, uint(i)+1)
		}
		h[6] = x0
		h[7] = (c4&0xff00ff00)*0x3D4D51CB + 2
		h[8] = x2
		h[9] = (c4>>16)*0x2C9277B5 + 4
		if full == 2 {
			h[10] = order(c8, 8)
			h[11] = (c4&0xffffff00)*0x6F4F2A35 + 5
			h[12] = uint32(pos&3)*0x3D4D51CB + c1*0x2F0B4C47 + (c4>>24)*0x5BD1E995 + 6
			h[13] = uint32((c8&0x00ff00ff00ff00ff)*golden64>>32) + 7
		}
	case 2:
		row := r.row
		var up, up2 uint32
		if pos >= row {
			up = uint32(s[pos-row])
		}
		if pos >= 2*row {
			up2 = uint32(s[pos-2*row])
		}
		col := uint32(pos % row)
		r.col = col
		k := 2
		if full != 0 {
			k = 6
			for i := range 6 {
				h[i] = order(c8, uint(i)+1)
			}
		} else {
			h[0], h[1] = order(c8, 2), order(c8, 3)
		}
		h[k] = (up<<8|c1)*0x2F0B4C47 + 5
		h[k+1] = (up<<8|up2)*0x3D4D51CB + 6
		h[k+2] = (col<<8|c1)*0x5BD1E995 + 7
		h[k+3] = (col<<8|up)*0x2C9277B5 + 8
		if full == 2 {
			var upl, upr uint32
			if pos > row {
				upl = uint32(s[pos-row-1])
			}
			if row > 1 && pos >= row {
				upr = uint32(s[pos-row+1])
			}
			h[10] = (up<<16|upl<<8|c1)*0x6F4F2A35 + 12
			h[11] = (col<<16|up<<8|up2)*0x9E3779B1 + 13
			h[12] = (up<<16|upr<<8|c1)*0x2545F491 + 14
			h[13] = (col<<8|(c4>>8&255))*0x85EBCA6B + 15
		}
	default:
		row, bpp, lim, m := r.row, r.bpp, r.lim, r.m
		ch := uint32(pos % bpp)
		r.ir = &m.ir[ch&3]
		pd := pixPredict(r.ir, s, pos, lim, r.off)
		r.pd = pd
		r.pd32 = int32(float64(pd*32) + 0.5)
		px := func(o int) uint32 {
			if pos >= lim+o {
				return uint32(s[pos-o])
			}
			return 0
		}
		w, n, nw, ne, p1, p2, pr := px(bpp), px(row), px(row+bpp), px(row-bpp), px(1), px(2), uint32(pd+0.5)
		gr := uint32(min(max(int32(w+n)-int32(nw), 0), 255))
		ea := int32(64)
		if pos >= lim+row+bpp {
			ea = pixEnergy(&m.ierr, pos, row, bpp)
		}
		r.slope = 13107200 / (8*ea + 30)
		eq := uint32(0)
		for _, x := range [7]int32{4, 10, 20, 36, 60, 100, 180} {
			if ea >= x {
				eq++
			}
		}
		e1 := min(uint32(m.ierr[(pos-1)&(pixErr-1)])>>2, 31)
		v1, v3, v5, v6, v7, v8 := pr<<3|eq, w<<16|n<<8|nw, p1<<16|p2<<8|n, pr<<8|e1<<3|eq>>1, gr<<3|eq, n<<8|ne
		if full != 0 {
			h[0], h[1], h[2], h[3], h[4] = pr, v1, w<<8|n, v3, (w<<24|n<<16|nw<<8|ne)*0x2F0B4C47
			h[5], h[6], h[7], h[8], h[9] = v5, v6, v7, v8, p1<<8|w
			if full == 2 {
				nn, ww := px(2*row), px(2*bpp)
				h[10], h[11] = (pr<<8|w)+1<<24, (pr<<8|n)+2<<24
				h[12], h[13] = (n<<16|nn<<8|ne)+3<<24, (w<<16|ww<<8|gr)+4<<24
			}
		} else {
			h[0], h[1], h[2], h[3], h[4], h[5] = v1, v3, v5, v6, v7, v8
		}
		for i := range h[:r.na] {
			h[i] = (h[i]^ch<<28)*0x9E3779B1 + uint32(i)*0x5BD1E995 + 11
		}
		r.col = pr
	}
}

// code codes s[a, end); s[0, a) is what the model has seen so far.
func (m *mix) code(c *rc, s []byte, a, end int, par uint32) {
	r := &mixRun{m: m, s: s, par: par, row: int(par & 16383), bpp: pixBpp[par>>14&3], lim: a, c8: last8(s, a),
		word: m.word, prev: m.prev, prev2: m.prev2, line: m.line, line2: m.line2}
	mode := 2 // text, binary, records, pixels, code
	if par >= parCode {
		mode, r.bpp = 4, 0
		if par&4 != 0 {
			r.arm = &armState{}
		}
	} else if r.bpp != 0 {
		mode = 3
		r.off = newPixOffsets(r.row, r.bpp)
	} else if par < 2 {
		mode = int(par)
	}
	r.mode = mode
	full, nctx, mask := m.full, mixContexts[m.full], m.tabMask
	na := nctx // active contexts
	if full == 1 && mode == 0 {
		na = 9
	}
	r.na = na
	set := min(mode, 3)                                                              // code borrows the weights for pixels
	nord := [3][5]int{{4, 4, 2, 6, 4}, {5, 6, 6, 6, 6}, {6, 6, 6, 6, 6}}[full][mode] // plain orders come first
	mptr, mlen, mhist, skip := m.mptr, m.mlen, m.mhist, m.skip
	dec := c.mode == rcDec
	var tabs [16][]bucket
	for i := range nctx {
		tabs[i] = m.tab[i*(int(mask)+1) : (i+1)*(int(mask)+1)]
	}
	lanes, laneO0 := 2*nctx+4, 2*nctx
	ind, wC0, wState, wFinal := &m.ind[set], &m.wC0[set], &m.wState[set], &m.wFinal[set]

	var (
		in   [mixIn]int32      // mixer inputs
		xx   [mixIn / 2]uint64 // the same, in pairs
		cur  [16]*bucket
		sl   [16]uint32 // the slots of this bit
		sx   [16]uint32 // their places in ind
		x, k [16]uint32 // bucket numbers, check values

		guess sureGuess

		touch int32
	)
	for pos := a; pos < end; pos++ {
		c1, c4 := uint32(r.c8)&255, uint32(r.c8)
		if r.arm != nil && (uint32(pos)-par)&3 == 0 {
			r.arm.next(c4)
		}
		guess.n = 0
		next := uint32(0)       // what follows the match
		if skip && mhist != 0 { // follow the match, even after a mistake
			ok := uint32(s[mptr]) == c1
			mptr++
			mhist = mhist * 2 & 255
			if ok {
				mhist |= 1
				mlen = min(mlen+1, 65535)
			} else {
				mlen = 0
			}
			if mhist != 0 && mode != 3 {
				next = uint32(s[mptr])
				m.sure.guess(&guess, mlen, mhist, c4, r.word, next)
				if guess.p >= sureMin {
					yes := 0
					if !dec && uint32(s[pos]) == next {
						yes = 1
					}
					yes = c.bit(uint32(guess.p), yes)
					guess.learn(yes != 0)
					guess.n = 0
					if yes != 0 {
						s[pos] = byte(next)
						r.history(pos, c1, next)
						continue
					}
				}
			}
		}
		mh := int((r.c8 & 0xffffffffffff) * golden64 >> (m.mmShift & 63))
		cand := int(m.mm[mh])
		r.contexts(pos)

		// ---- long match: where did the last six bytes occur before? ----
		if skip {
			if mlen < matchMin && pos >= matchMin && cand != 0 { // a better one?
				n := 0
				for n < 32 && n < cand && s[cand-1-n] == s[pos-1-n] {
					n++
				}
				if n >= matchMin {
					mptr, mlen, mhist = cand, n, 255
				}
			}
		} else if mlen > 0 && uint32(s[mptr]) == c1 {
			mptr++
			if mlen < 65535 {
				mlen++
			}
		} else {
			mlen = 0
		}
		if pos >= matchMin {
			if !skip && mlen == 0 && cand != 0 {
				mptr = cand
				for mlen < 400 && mlen < mptr && s[mptr-1-mlen] == s[pos-1-mlen] {
					mlen++
				}
				if mlen < matchMin {
					mlen = 0
				}
			}
			m.mm[mh] = uint32(pos)
		}
		ml, mq, expect := mlen, 1, uint32(0)
		switch {
		case mlen < 16:
		case mlen < 32:
			ml, mq = 16+(mlen-16)/4, 2
		case mlen < 400:
			ml, mq = 20+mlen/32, 3
		default:
			ml, mq = 40, 3
		}
		if skip && mlen == 0 && mhist != 0 {
			ml = 41 + int(mhist>>1&1)
		}
		if mlen > 0 || (skip && mhist != 0) {
			expect = uint32(s[mptr]) | 256
		}
		lr := int32(393 + 5369856/(4096+m.seen))
		if m.seen < 1<<30 {
			m.seen++
		}
		col := r.col
		var wbs *[8]weights
		var o3 uint32
		if full != 0 {
			switch mode {
			case 3, 4:
				wbs = (*[8]weights)(m.wPix[col*8:])
			case 2:
				wbs = (*[8]weights)(m.wCol[(col&255)*8:])
			default:
				wbs = (*[8]weights)(m.wC1[c1*8:])
			}
			o3 = (uint32(r.c8) & 0xffffff) * 0x9E3779B1 >> 16
		}
		o1 := r.near
		if mode == 3 {
			o1 = col
		}
		c0 := uint32(1)
		byt := 0
		if !dec {
			byt = int(s[pos])
		}
		h := &r.h

		for b := 7; b >= 0; b-- {
			if b == 7 || b == 3 {
				// first load all check values, then look at them one by one: the
				// processor can wait for several cache misses at the same time
				for i, t := range tabs[:na] {
					if b == 3 {
						h[i] += c0 * 0x6F4F2A35
					}
					x[i&15] = h[i] * 0x9E3779B1 >> 7 & mask
					k[i&15] = t[x[i&15]][0]
				}
				for i, t := range tabs[:na] {
					cur[i&15] = findBucket(t, x[i&15], k[i&15], h[i])
				}
			}
			row1 := &m.apm1[(c0|o1<<8)&0xffff]
			row2 := row1
			if full != 0 {
				row2 = &m.apm2[(o3^c0*0x9D5)&0xffff]
			}
			// there is no way to prefetch in Go, but a load nobody waits for does the same
			touch += row1[8] + row1[16] + row2[8] + row2[16]
			node := c0 & 15
			if b < 4 {
				node = 1<<(3-b) | c0&(1<<(3-b)-1)
			}

			// 1. every context predicts
			seen := 0
			for i, t := range cur[:na] {
				q := t[node&15]
				n := q >> 24
				ix := q>>14&0x3fc | uint32(countClass[n])
				sl[i&15], sx[i&15] = q, ix
				v0, v1 := stretch16(uint16(q))*int32(confidence[n])>>2, int32(0)
				if n != 0 {
					v1 = stretch16(ind[i][ix&1023])
					if i < nord {
						seen = i + 1
					}
				}
				in[(2*i)&31], in[(2*i+1)&31] = v0, v1
				xx[i&15] = uint64(int64(v0) + int64(v1)<<32)
			}
			mbit, ms := -1, 0
			if expect>>(b+1) == c0 {
				mbit, ms = int(expect>>b)&1, mq
			}
			q0 := m.order0[c0&255]
			n0 := q0 >> 24
			ip0 := &ind[mixCtx][(q0>>14&0x3fc|uint32(countClass[n0]))&1023]
			var v0, v1, vm int32
			if mode == 3 {
				v := int32(c0 << (b + 1) & 255)
				v0 = stretch16(logisticBit(v, 1<<b, r.pd32, r.slope))
				v1 = stretch16(logisticBit(v, 1<<b, r.pd32, r.slope*2/5))
			} else {
				v0 = stretch16(uint16(q0)) * int32(confidence[n0]) >> 2
				if n0 != 0 {
					v1 = stretch16(*ip0)
				}
			}
			if mbit >= 0 {
				vm = stretch16(m.mmP[ml&63])
				if mbit == 0 {
					vm = -vm
				}
			}
			in[laneO0&31], in[(laneO0+1)&31], in[(laneO0+2)&31], in[(laneO0+3)&31] = v0, v1, vm, 77
			xx[nctx&15] = uint64(int64(v0) + int64(v1)<<32)
			xx[(nctx+1)&15] = uint64(int64(vm) + 77<<32)

			// 2. a small gated network combines them
			wa, wc := &wC0[c0&255], &wState[(seen*32+ms*8+b)&255]
			w2 := &wFinal[(ms*256+int(c0))&1023]
			var wb *weights
			var da, db, dc int32
			var st64 int64
			if full != 0 {
				wb = &wbs[b]
				da, db, dc = dot3(wa, wb, wc, &in, lanes)
				st64 = (int64(da)*int64(w2[0]) + int64(db)*int64(w2[1]) + int64(dc)*int64(w2[2])) >> 16
			} else {
				da, dc = dot2(wa, wc, &in, lanes)
				st64 = (int64(da)*int64(w2[0]) + int64(dc)*int64(w2[2])) >> 16
			}
			st := int32(min(max(st64, -sqMax), sqMax))
			p0 := squash14(st)
			// adaptive probability maps: "when the network says st, what really happens?"
			ax := uint32(st + 12*16384)
			aj, af := ax>>14&31, int32(ax&16383)>>7
			as := (aj + uint32(af)>>6) & 31
			q1 := (row1[aj]*(128-af) + row1[(aj+1)&31]*af) >> 13
			var p int32
			if full != 0 {
				q2 := (row2[aj]*(128-af) + row2[(aj+1)&31]*af) >> 13
				p = (2*p0 + 3*q1 + 3*q2) >> 3
			} else {
				p = (p0 + q1) >> 1
			}
			p = min(max(p, 1), 65535)

			// 3. code the bit
			bit := c.bit(uint32(p), byt>>b&1)

			// 4. learn from it
			y := -int32(bit) & 65535
			e2 := int64(y - p0)
			w2[0] = clampW2(int64(w2[0]) + e2*int64(da)>>23)
			w2[2] = clampW2(int64(w2[2]) + e2*int64(dc)>>23)
			train(wa, &xx, (y-squash14(da))*lr>>10, lanes)
			train(wc, &xx, (y-squash14(dc))*lr>>10, lanes)
			y22 := int32(bit) << 22
			row1[as] += (y22 - row1[as]) >> 6
			if full != 0 {
				w2[1] = clampW2(int64(w2[1]) + e2*int64(db)>>23)
				train(wb, &xx, (y-squash14(db))*lr>>10, lanes)
				row2[as] += (y22 - row2[as]) >> 6
			}
			for i, t := range cur[:na] {
				q := sl[i&15]
				if q>>24 != 0 {
					ip := &ind[i][sx[i&15]&1023]
					*ip += uint16((y - int32(*ip)) >> 7)
				}
				t[node&15] = slotUpdate(q, uint32(bit))
			}
			if n0 != 0 {
				*ip0 += uint16((y - int32(*ip0)) >> 7)
			}
			m.order0[c0&255] = slotUpdate(q0, uint32(bit))
			if mbit >= 0 {
				t := int32(0)
				if mbit == bit {
					t = 65535
				}
				pm := &m.mmP[ml&63]
				*pm += uint16((t - int32(*pm)) >> 7)
			}
			c0 = c0*2 + uint32(bit)
		}

		ch := c0 & 255
		if guess.n != 0 {
			guess.learn(ch == next)
		}
		if dec {
			s[pos] = byte(ch)
		}
		if mode == 3 {
			m.ierr[pos&(pixErr-1)] = uint16(abs32(int32(ch) - int32(col)))
			r.ir.update(float64(ch) - r.pd)
		}
		r.history(pos, c1, ch)
	}
	m.touch = touch
	m.word, m.prev, m.prev2, m.line, m.line2, m.mptr, m.mlen, m.mhist = r.word, r.prev, r.prev2, r.line, r.line2, mptr, mlen, mhist
}

// history adds the byte ch, which follows c1, to what the contexts are made of.
func (r *mixRun) history(pos int, c1, ch uint32) {
	if r.mode == 4 && r.arm == nil {
		r.x86.next(uint32(r.c8)>>8&255, c1, ch, r.par&1 != 0)
	}
	r.c8 = r.c8<<8 | uint64(ch)
	if ch >= 'A' && ch <= 'Z' {
		ch += 32
	}
	if (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch >= 128 {
		r.word = (r.word + ch + 1) * 0x2C9277B5
	} else if r.word != 0 {
		r.prev2, r.prev, r.word = r.prev, r.word, 0
	}
	if ch == 10 {
		r.line2, r.line = r.line, pos+1
	}
}
