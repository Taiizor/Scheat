package scheat

// Per-segment analysis: text, records, pixels, sound or incompressible?
// Encoder only. Counterpart of c/src/analyse.c.

import (
	"encoding/binary"
	"math"
	"math/bits"
)

const (
	chunk     = 32 // segments analysed by one job
	ltBits    = 18
	recordMax = 1024
	costMax   = math.MaxUint64 >> 8
)

type analysis struct {
	s       []byte
	nseg    int
	kind    []uint8 // results, one per segment
	par     []uint32
	hints   *hints
	mixing  bool // the general coder is the context mixer (levels 6-9)
	signals bool // look for unannounced audio and images
}

// lg is log2(v) with 16 fraction bits, interpolated linearly.
func lg(v uint64) uint32 {
	n := bits.Len64(v) - 1
	if n > 16 {
		v >>= n - 16
	} else {
		v <<= 16 - n
	}
	return uint32(n)*65536 + uint32(v) - 65536
}

// order0Cost is the cost of the segment with a plain order-0 model.
func order0Cost(s []byte) uint64 {
	var c [256]uint32
	for _, x := range s {
		c[x]++
	}
	t := uint64(0)
	for _, k := range c {
		if k != 0 {
			t += uint64(k) * uint64(lg(uint64(len(s)))-lg(uint64(k)))
		}
	}
	return t
}

// lightModel is a miniature of the mixing model: orders 1-3.
type lightModel struct {
	t    [3][1 << ltBits]uint16
	w    [3]int32
	each [seg]uint32 // the cost of every byte in the last segment
}

func (l *lightModel) cost(s []byte, a, end int) uint64 {
	const mask = 1<<ltBits - 1
	cost := uint64(0)
	w0, w1, w2 := l.w[0], l.w[1], l.w[2]
	for pos := a; pos < end; pos++ {
		before := cost
		c := uint32(last8(s, pos))
		h0, h1, h2 := c&255<<8, c&0xffff*0x9E3779B1>>(32-ltBits), (c&0xffffff+1)*0x85EBCA6B>>(32-ltBits)
		c0, x := uint32(1), uint32(s[pos])
		for b := 7; b >= 0; b-- {
			bit := x >> b & 1
			ci := c0 * 0x9E35
			q0, q1, q2 := &l.t[0][(h0|c0)&mask], &l.t[1][(h1^ci)&mask], &l.t[2][(h2^ci)&mask]
			x0, x1, x2 := stretch16(*q0), stretch16(*q1), stretch16(*q2)
			p := squash14(w0*x0>>10 + w1*x1>>10 + w2*x2>>10)
			y := -int32(bit) & 65535
			cost += uint64(rcCost(uint32(max(p, 1)), int(bit)))
			e := (y - p) * 197 >> 10
			w0 += (x0*e + 8192) >> 14
			w1 += (x1*e + 8192) >> 14
			w2 += (x2*e + 8192) >> 14
			*q0 += uint16((y - int32(*q0)) >> 4)
			*q1 += uint16((y - int32(*q1)) >> 4)
			*q2 += uint16((y - int32(*q2)) >> 4)
			c0 = c0*2 + bit
		}
		l.each[pos-a] = uint32(cost - before)
	}
	l.w = [3]int32{w0, w1, w2}
	return cost
}

// repeated is the part of that cost that a dictionary saves: what repeats
// something not far back. Tables do that, signals never.
func (l *lightModel) repeated(s []byte, a, end int) uint64 {
	const window, length, token = 1 << 18, 16, 24 << 16
	from := max(a-window, 0)
	last := make([]uint32, 1<<16)
	sum, done := uint64(0), a
	for i := from; i+length <= end; i++ {
		p := s[i : i+length : i+length]
		h := le32(p)*0x9E3779B1 ^ le32(p[4:])*0x85EBCA6B ^ le32(p[8:])*0xC2B2AE35 ^ le32(p[12:])*0x27D4EB2F
		q := &last[h>>16]
		if i >= a && *q != 0 && string(s[from+int(*q)-1:from+int(*q)-1+length]) == string(p) {
			t := uint64(0)
			for _, x := range l.each[max(i, done)-a : i+length-a] {
				t += uint64(x)
			}
			if i > done || done == a {
				t -= min(t, token)
			}
			sum += t
			done = i + length
		}
		*q = uint32(i-from) + 1
	}
	return sum
}

// diffCost: 16-bit samples: roughly how many bits do the differences between neighbours need?
func diffCost(s []byte, step int) uint64 {
	sum, n := uint64(0), uint64(0)
	for p := step; p+1 < len(s); p += 2 {
		d := int32(int16(le16(s[p:]))) - int32(int16(le16(s[p-step:])))
		sum += uint64(abs32(d))
		n++
	}
	if n == 0 {
		return costMax
	}
	return uint64(lg(sum*256/n+128)-6*65536) * n
}

// rowWidth: 16-bit images: how many samples back does the data resemble itself most?
func rowWidth(s []byte, a, end int, prev uint32) uint32 {
	const n = 4096
	t0 := a
	if a < 2*sigWMax {
		t0 += 2 * sigWMax
	}
	if t0+2*n > end {
		return 0
	}
	var x [n + sigWMax]int32
	for i := range x {
		x[i] = int32(int16(le16(s[t0-2*sigWMax+2*i:])))
	}
	sum, best, dp, w := uint64(0), uint32(math.MaxUint32), uint32(math.MaxUint32), uint32(0)
	p := x[sigWMax:]
	for k := uint32(32); k <= sigWMax; k++ {
		q := x[sigWMax-k:][:len(p)]
		d := uint32(0)
		for i, v := range p {
			v -= q[i]
			m := v >> 31
			d += uint32((v ^ m) - m)
		}
		sum += uint64(d)
		if k == prev {
			dp = d
		}
		if d < best {
			best, w = d, k
		}
	}
	if uint64(best)*10 > sum/(sigWMax-31)*7 {
		return 0
	}
	if prev != 0 && dp <= best+best/5 { // change the width only for a reason
		return prev
	}
	return w
}

// equalBytes counts the positions at which p and q hold the same byte.
func equalBytes(p, q []byte) uint32 {
	const low, ones = 0x7f7f7f7f7f7f7f7f, 0x0101010101010101
	c := uint64(0)
	q = q[:len(p)]
	for len(p) >= 8 {
		// up to 255 rounds add one per equal byte to eight counters of 8 bits
		k := uint64(0)
		m := min(len(p)&^7, 255*8)
		pp, qq := p[:m], q[:m]
		for len(pp) >= 8 && len(qq) >= 8 {
			x := binary.LittleEndian.Uint64(pp) ^ binary.LittleEndian.Uint64(qq)
			k += ^((x&low + low) | x | low) >> 7 & ones
			pp, qq = pp[8:], qq[8:]
		}
		k = k&0x00ff00ff00ff00ff + k>>8&0x00ff00ff00ff00ff
		c += k * 0x0001000100010001 >> 48
		p, q = p[m:], q[m:]
	}
	for i, x := range p {
		if x == q[i] {
			c++
		}
	}
	return uint32(c)
}

// layout: text (0), binary (1), or records: at which distance do bytes repeat most often?
func layout(s []byte) uint32 {
	n, txt := len(s), 0
	for _, x := range s {
		if (x >= 32 && x < 127) || x == 10 || x == 13 || x == 9 || x >= 0xC2 {
			txt++
		}
	}
	if txt*100 >= n*90 {
		return 0
	}
	if n < 4*recordMax {
		return 1
	}
	var cnt [recordMax + 1]uint32
	best, rb, sum := uint32(0), 0, uint64(0)
	for r := 3; r <= recordMax; r++ {
		c := equalBytes(s[recordMax:], s[recordMax-r:])
		cnt[r] = c
		sum += uint64(c)
		if c > best {
			best, rb = c, r
		}
	}
	avg := sum / (recordMax - 2)
	if uint64(best)*2 < avg*5 || uint64(best)*20 < avg*20+uint64(n) {
		return 1
	}
	for r := 3; r < rb; r++ { // the record itself, not a multiple
		if rb%r == 0 && uint64(cnt[r])*5 > avg+4*uint64(best) {
			return uint32(r)
		}
	}
	return uint32(rb)
}

func dryCost(g *sig, s []byte, a, end, kind int, par uint32, cont bool) uint64 {
	c := rc{mode: rcDry}
	g.code(&c, s, a, end, kind, par, cont) // only reads s: the coder runs dry
	return c.cost
}

func (A *analysis) chunk(j int) {
	s, i0 := A.s, j*chunk
	var l *lightModel
	var g [3]*sig // mono, stereo, image
	W := uint32(0)
	for i := i0; i < min(i0+chunk, A.nseg); i++ {
		a := i * seg
		end := min(a+seg, len(s))
		raw := uint64(end-a) << 19
		kind, par := segGen, uint32(0)
		H := A.hints.at(a, end)
		h0 := order0Cost(s[a:end])
		if H != nil && (H.kind == segGen || H.kind == segPix8) {
			if A.mixing || H.kind == segPix8 {
				par = H.par
			}
			if !A.mixing {
				kind = int(H.kind)
			}
			A.kind[i], A.par[i] = uint8(kind), par
			continue
		}
		d0, d1, d2 := diffCost(s[a:end], 2), diffCost(s[a+1:end], 2), diffCost(s[a:end], 4)
		sound := H != nil || (A.signals && min(d0, d1, d2) < h0-h0/16)
		noise := h0 > raw-raw/64
		if sound || noise {
			if l == nil {
				l = &lightModel{w: [3]int32{26214, 26214, 26214}}
				for k := range l.t {
					for q := range l.t[k] {
						l.t[k][q] = 32768
					}
				}
				if i > 0 { // warm up on the previous segment
					l.cost(s, a-seg, a)
				}
			}
			L := l.cost(s, a, end)
			best := uint64(costMax)
			if sound {
				for k := range g {
					if g[k] == nil {
						g[k] = &sig{}
					}
				}
				if H != nil {
					frame := int(sigFrame(int(H.kind), H.par))
					ph := 0
					if H.a > a {
						ph = (H.a - a) % frame
					} else {
						ph = (frame - (a-H.a)%frame) % frame
					}
					kind = int(H.kind)
					par = H.par&sigPhaseMask | uint32(ph)<<sigPhaseShift
					best = dryCost(g[0], s, a, end, kind, par, false)
				} else {
					ph := uint32(0)
					if d1 < d0 && d1 < d2 {
						ph = 1 << sigPhaseShift
					}
					mono, st := dryCost(g[0], s, a, end, segMono, ph, false), dryCost(g[1], s, a, end, segStereo, ph, false)
					w, img := uint32(0), uint64(costMax)
					if ph == 0 {
						w = rowWidth(s, a, end, W)
					}
					if w != 0 {
						img = dryCost(g[2], s, a, end, segMono, w, i > i0 && w == W)
					}
					best, kind, par = mono, segMono, ph
					if img < best-best/200 {
						best, par, W = img, w, w
					}
					if st < best-best/200 {
						best, kind, par = st, segStereo, ph
					}
				}
			}
			if sound && H == nil && best < L-L/32 {
				if t := l.repeated(s, a, end); t > raw/8 { // less: the plain background of a picture
					L -= t
				}
			}
			if !(best < L-L/32 && best < raw-raw/100) {
				par, kind = 0, segGen
				if L > raw-raw/500 {
					kind = segRaw
				}
			}
		}
		if kind == segGen {
			par = 0
			if A.mixing {
				par = layout(s[a:end])
			}
		}
		A.kind[i], A.par[i] = uint8(kind), par
	}
}

// run decides how each 32 KB segment is modelled.
func (A *analysis) run(threads int) {
	if err := parallel(threads, (A.nseg+chunk-1)/chunk, A.chunk); err != nil {
		fail(err)
	}
	if !A.mixing {
		return
	}
	// a record length is only credible if most neighbouring segments agree
	p := append([]uint32(nil), A.par...)
	for i := range A.nseg {
		if A.kind[i] != segGen || p[i] < 2 || p[i] > recordMax || A.hints.at(i*seg, min((i+1)*seg, len(A.s))) != nil {
			continue
		}
		same, all := 0, 0
		for k := max(i-4, 0); k <= i+4 && k < A.nseg; k++ {
			if A.kind[k] == segGen && p[k] != 0 && p[k] < parCode {
				all++
				if p[k] == p[i] {
					same++
				}
			}
		}
		if same*2 <= all {
			A.par[i] = 1
		}
	}
}

// ---------- sorted text ----------

const (
	textMin   = 64 // segments: with less, the mixer needs less space
	textTrial = 8  // segments
)

// findText looks for text that is better sorted. Sorting codes prose and
// databases ten times as fast as the mixer, and as well if there is enough of
// them; program sources, tables and markup need up to a third more space with it.
// So each megabyte is first compared with what the fastest level makes of it,
// which rules out programs. Then a piece is coded with both; similar neighbours
// share the answer. full, tabBits: the model they are compared with.
func (A *analysis) findText(threads, full, tabBits int) {
	var list []int
	for i, k := range A.kind {
		if k == segGen && A.par[i] <= recordMax {
			list = append(list, i)
		}
	}
	if len(list) < textMin {
		return
	}
	// the middle of a chunk: n segments, and what they contain
	middle := func(j, n int) ([]int, []byte) {
		c := list[j*chunk : min((j+1)*chunk, len(list))]
		c = c[(len(c)-n)/2:][:n]
		s := make([]byte, 0, n*seg)
		for _, i := range c {
			s = append(s, A.s[i*seg:min((i+1)*seg, len(A.s))]...)
		}
		return c, s
	}
	sortedSize := func(s []byte) int {
		t, _ := bwtSort(s)
		c := newEncoder()
		bwtCode(c, t)
		c.finish()
		return len(c.out)
	}
	type trial struct {
		sorted, ratio int // bytes; compared with level 1, in percent
		like          int // who is tested instead; -1: nobody
		yes           bool
	}
	trials := make([]trial, (len(list)+chunk-1)/chunk)
	whole := func(j int) bool { return len(list)-j*chunk >= textTrial } // or the rest at the end
	err := parallel(threads, len(trials), func(j int) {
		if !whole(j) {
			return
		}
		_, s := middle(j, textTrial/2)
		t := &trials[j]
		t.sorted = sortedSize(s)
		c := newEncoder()
		lzEncode(c, s, 1)
		c.finish()
		t.ratio = t.sorted * 100 / (len(c.out) + 1)
	})
	last := -1
	for j := range trials {
		t := &trials[j]
		t.like = -1
		if !whole(j) {
			if j > 0 {
				t.like = trials[j-1].like
			}
			break
		}
		if t.ratio > 92 {
			continue
		}
		near := false
		if last >= 0 {
			l := &trials[last]
			near = t.ratio <= l.ratio+5 && l.ratio <= t.ratio+5 && t.sorted <= l.sorted/4*5 && l.sorted <= t.sorted/4*5
		}
		if !near {
			last = j
		}
		t.like = last
	}
	if err == nil {
		err = parallel(threads, len(trials), func(j int) {
			if trials[j].like != j {
				return
			}
			list, s := middle(j, textTrial)
			size := sortedSize(s)
			m, c := newMix(len(s), full, tabBits, true), newEncoder()
			for k, i := range list {
				m.code(c, s, k*seg, min((k+1)*seg, len(s)), A.par[i])
			}
			c.finish()
			trials[j].yes = size*100 <= len(c.out)*110
		})
	}
	if err != nil {
		fail(err)
	}
	var text []int
	for i, x := range list {
		if l := trials[i/chunk].like; l >= 0 && trials[l].yes {
			text = append(text, x)
		}
	}
	if len(text) >= textMin {
		for _, i := range text {
			A.kind[i], A.par[i] = segText, 0
		}
	}
}
