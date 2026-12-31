package scheat

// Lossless JPEG recompression: undo the Huffman coding, model the DCT
// coefficients, and rebuild the file bit for bit. Baseline, extended and
// progressive Huffman JPEGs with 8 bits per sample are supported.
// Counterpart of c/src/jpeg.c.
//
// The coefficient model builds on ideas from PackJPG and Lepton: neighbouring
// blocks predict magnitudes, and pixels should continue across block edges.

import "math/bits"

// zz: zigzag -> natural order (row * 8 + column)
var zz = [64]uint8{
	0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
	35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63}

type jpegBlock [64]int16

type jpegHuff struct {
	bits    [17]uint8
	val     [256]uint8
	code    [256]uint16
	size    [256]uint8
	ok      bool
	maxcode [18]int32
	delta   [17]int32
}

// jpegComp is one colour component: bw x bh blocks stored, rw x rh real.
type jpegComp struct {
	id, h, v, tq   int
	bw, bh, rw, rh int
	coef           []int16
}

// need makes room for the first n blocks. The memory grows with the data that
// was really found, so that false starts of a picture cost nothing.
func (c *jpegComp) need(n int) {
	if n*64 <= len(c.coef) {
		return
	}
	full := c.bw * c.bh * 64
	b := make([]int16, min(full, max(n*64, len(c.coef)*4)))
	copy(b, c.coef)
	c.coef = b
}
func (c *jpegComp) block(i int) *jpegBlock { return (*jpegBlock)(c.coef[i*64:]) }

type jpegScan struct {
	n              int
	ci, td, ta     [4]int
	ss, se, ah, al int
}

const jpegMaxScans = 200

type jpeg struct {
	nc         int
	prog       bool
	pad        int // fill bit before markers, -1: not seen yet
	coefBytes  uint64
	maxCoef    uint64
	w, h       int
	mcux, mcuy int
	ri         int
	hmax, vmax int
	c          [4]jpegComp
	q          [4][64]uint16 // natural order
	dc, ac     [4]jpegHuff
}

// ---------- entropy coded segments ----------

type jpegReader struct {
	b             []byte
	pos           int
	acc           uint32
	cnt, bad, pad int
}

func (r *jpegReader) fill() {
	for r.cnt <= 24 {
		v := uint32(0)
		if r.pos < len(r.b) && r.b[r.pos] != 0xff {
			v = uint32(r.b[r.pos])
			r.pos++
		} else if r.pos+1 < len(r.b) && r.b[r.pos+1] == 0 {
			v = 0xff
			r.pos += 2
		} else { // a marker or the end: feed zeros, notice later
			if r.bad++; r.bad > 16 {
				return
			}
		}
		r.acc |= v << (24 - r.cnt)
		r.cnt += 8
	}
}
func (r *jpegReader) get(k int) uint32 {
	if k == 0 {
		return 0
	}
	if r.cnt < k {
		r.fill()
	}
	v := r.acc >> (32 - k)
	r.acc <<= k
	r.cnt -= k
	if r.cnt < 0 {
		r.cnt, r.bad = 0, 99
	}
	return v
}

// align leaves the entropy coded data: the unread bits must be padding. It returns false on trouble.
func (r *jpegReader) align() bool {
	over := r.bad // bytes invented by fill
	if over > 16 {
		over = 99
	}
	left := r.cnt - over*8
	if left < 0 {
		return false
	}
	for ; left >= 8; left -= 8 { // give back whole bytes
		if r.b[r.pos-1] == 0 && r.pos >= 2 && r.b[r.pos-2] == 0xff {
			r.pos--
		}
		r.pos--
	}
	if left != 0 {
		v, ones := r.acc>>(32-left), uint32(1)<<left-1
		if v != 0 && v != ones {
			return false
		}
		p := b2i(v != 0)
		if r.pad >= 0 && r.pad != p {
			return false
		}
		r.pad = p
	}
	r.acc, r.cnt, r.bad = 0, 0, 0
	return true
}

type jpegWriter struct {
	out *buf
	acc uint64
	cnt int
}

func (w *jpegWriter) put(v uint32, k int) {
	w.acc = w.acc<<k | uint64(v&(1<<k-1))
	w.cnt += k
	for w.cnt >= 8 {
		x := byte(w.acc >> (w.cnt - 8))
		w.out.u8(x)
		if x == 255 {
			w.out.u8(0)
		}
		w.cnt -= 8
	}
}
func (w *jpegWriter) align(pad int) {
	if w.cnt != 0 {
		v := uint32(0)
		if pad != 0 {
			v = 255
		}
		w.put(v, 8-w.cnt)
	}
}

func (h *jpegHuff) build() bool {
	k, code := 0, int32(0)
	h.size = [256]uint8{}
	for l := 1; l <= 16; l++ {
		h.delta[l] = int32(k) - code
		for range h.bits[l] {
			v := h.val[k]
			if h.size[v] != 0 { // a symbol with two codes could not be rebuilt
				return false
			}
			h.code[v] = uint16(code)
			h.size[v] = uint8(l)
			k++
			code++
		}
		h.maxcode[l] = -1
		if h.bits[l] != 0 {
			h.maxcode[l] = code - 1
		}
		if code > 1<<l {
			return false
		}
		code <<= 1
	}
	h.ok = true
	return true
}
func (r *jpegReader) huff(h *jpegHuff) int {
	if r.cnt < 16 {
		r.fill()
	}
	for l := 1; l <= 16; l++ {
		code := int32(r.acc >> (32 - l))
		if code <= h.maxcode[l] {
			r.acc <<= l
			r.cnt -= l
			if r.cnt < 0 {
				r.cnt, r.bad = 0, 99
			}
			return int(h.val[(code+h.delta[l])&255])
		}
	}
	r.bad = 99
	return 0
}
func jpegExtend(v uint32, s int) int32 {
	if s != 0 && v < 1<<(s-1) {
		return int32(v) - 1<<s + 1
	}
	return int32(v)
}

// jpegPass is one pass over a scan, either reading (r) or writing (w) entropy coded data.
type jpegPass struct {
	j      *jpeg
	s      *jpegScan
	r      *jpegReader
	w      *jpegWriter
	pred   [4]int32
	eobrun uint32 // writing: pending end-of-band run,
	nbits  int    // and correction bits
	corr   [1100]uint8
	left   int // MCUs until the next restart marker
	rst    byte
}

func (p *jpegPass) putSym(h *jpegHuff, sym int) {
	if h.size[sym&255] == 0 {
		corrupt()
	}
	p.w.put(uint32(h.code[sym&255]), int(h.size[sym&255]))
}
func (p *jpegPass) readDC(k int, b *jpegBlock) bool {
	s := p.s
	if s.ah != 0 {
		if p.r.get(1) != 0 {
			b[0] |= 1 << s.al
		}
		return true
	}
	t := p.r.huff(&p.j.dc[s.td[k]])
	if t > 15 {
		return false
	}
	p.pred[k] += jpegExtend(p.r.get(t), t)
	v := int64(p.pred[k]) << s.al
	if v > 32767 || v < -32768 {
		return false
	}
	b[0] = int16(v)
	return true
}
func (p *jpegPass) writeDC(k int, b *jpegBlock) {
	s := p.s
	v := int32(b[0]) >> s.al
	if s.ah != 0 {
		p.w.put(uint32(v)&1, 1)
		return
	}
	d := v - p.pred[k]
	p.pred[k] = v
	t := bits.Len32(mag(d))
	if t > 16 {
		corrupt()
	}
	p.putSym(&p.j.dc[s.td[k]], t)
	if t != 0 {
		if d < 0 {
			d--
		}
		p.w.put(uint32(d), t)
	}
}

// readAC: sequential, or first pass of a band.
func (p *jpegPass) readAC(h *jpegHuff, b *jpegBlock) bool {
	if p.eobrun != 0 {
		p.eobrun--
		return true
	}
	s, r := p.s, p.r
	for k := max(s.ss, 1); k <= s.se; k++ {
		rs := r.huff(h)
		run, z := rs>>4, rs&15
		if z == 0 {
			if run == 15 {
				k += 15
				continue
			}
			if run != 0 && !p.j.prog {
				return false
			}
			p.eobrun = 1<<run - 1 + r.get(run)
			break
		}
		k += run
		if k > s.se {
			return false
		}
		v := int64(jpegExtend(r.get(z), z)) << s.al
		if v > 32767 || v < -32767 {
			return false
		}
		b[zz[k&63]&63] = int16(v)
	}
	return true
}
func (p *jpegPass) flushEOB(h *jpegHuff) {
	if p.eobrun != 0 {
		n := bits.Len32(p.eobrun) - 1
		p.putSym(h, n<<4)
		if n != 0 {
			p.w.put(p.eobrun, n)
		}
		p.eobrun = 0
	}
	for _, x := range p.corr[:p.nbits] {
		p.w.put(uint32(x), 1)
	}
	p.nbits = 0
}
func (p *jpegPass) writeAC(h *jpegHuff, b *jpegBlock) {
	s := p.s
	run := 0
	for k := max(s.ss, 1); k <= s.se; k++ {
		v := int32(b[zz[k&63]&63])
		m := mag(v) >> s.al
		if m == 0 {
			run++
			continue
		}
		if p.j.prog {
			p.flushEOB(h)
		}
		for ; run > 15; run -= 16 {
			p.putSym(h, 0xf0)
		}
		t := bits.Len32(m)
		p.putSym(h, run<<4|t&15)
		if v < 0 {
			m = ^m
		}
		p.w.put(m, t)
		run = 0
	}
	if run == 0 {
		return
	}
	if !p.j.prog {
		p.putSym(h, 0)
		return
	}
	if p.eobrun++; p.eobrun == 0x7fff {
		p.flushEOB(h)
	}
}
func (p *jpegPass) readRefine(h *jpegHuff, b *jpegBlock) bool {
	s, r := p.s, p.r
	p1 := int16(1) << s.al
	k := s.ss
	correct := func(q *int16) {
		if r.get(1) != 0 && mag(int32(*q))&uint32(p1) == 0 {
			if *q >= 0 {
				*q += p1
			} else {
				*q -= p1
			}
		}
	}
	if p.eobrun == 0 {
		for ; k <= s.se; k++ {
			rs := r.huff(h)
			run, z, v := rs>>4, rs&15, int16(0)
			if z != 0 {
				if z != 1 {
					return false
				}
				v = -p1
				if r.get(1) != 0 {
					v = p1
				}
			} else if run != 15 {
				p.eobrun = 1<<run + r.get(run)
				break
			}
			for ; k <= s.se; k++ {
				if x := &b[zz[k&63]&63]; *x != 0 {
					correct(x)
				} else if run--; run < 0 {
					break
				}
			}
			if z != 0 {
				if k > s.se {
					return false
				}
				b[zz[k&63]&63] = v
			}
			if r.bad > 16 {
				return false
			}
		}
	}
	if p.eobrun != 0 {
		for ; k <= s.se; k++ {
			if x := &b[zz[k&63]&63]; *x != 0 {
				correct(x)
			}
		}
		p.eobrun--
	}
	return true
}
func (p *jpegPass) writeRefine(h *jpegHuff, b *jpegBlock) {
	s := p.s
	run, last, nb := 0, 0, 0
	var own [64]uint8
	flushOwn := func() {
		for _, x := range own[:nb] {
			p.w.put(uint32(x), 1)
		}
		nb = 0
	}
	for k := s.ss; k <= s.se; k++ {
		if mag(int32(b[zz[k&63]&63]))>>s.al == 1 {
			last = k
		}
	}
	for k := s.ss; k <= s.se; k++ {
		v := int32(b[zz[k&63]&63])
		m := mag(v) >> s.al
		if m == 0 {
			run++
			continue
		}
		for run > 15 && k <= last {
			p.flushEOB(h)
			p.putSym(h, 0xf0)
			run -= 16
			flushOwn()
		}
		if m > 1 {
			own[nb&63] = uint8(m & 1)
			nb++
			continue
		}
		p.flushEOB(h)
		p.putSym(h, run<<4|1)
		p.w.put(uint32(b2i(v >= 0)), 1)
		flushOwn()
		run = 0
	}
	if run != 0 || nb != 0 {
		p.nbits += copy(p.corr[p.nbits:], own[:nb])
		if p.eobrun++; p.eobrun == 0x7fff || p.nbits > 937 { // limits of libjpeg
			p.flushEOB(h)
		}
	}
}
func (p *jpegPass) block(k int, b *jpegBlock) bool {
	s := p.s
	h := &p.j.ac[s.ta[k]]
	if p.r != nil {
		if s.ss == 0 && !p.readDC(k, b) {
			return false
		}
		if s.se != 0 {
			if s.ah != 0 {
				if !p.readRefine(h, b) {
					return false
				}
			} else if !p.readAC(h, b) {
				return false
			}
		}
		return p.r.bad <= 16
	}
	if s.ss == 0 {
		p.writeDC(k, b)
	}
	if s.se != 0 {
		if s.ah != 0 {
			p.writeRefine(h, b)
		} else {
			p.writeAC(h, b)
		}
	}
	return true
}

// restart is called before every MCU.
func (p *jpegPass) restart() bool {
	j := p.j
	if j.ri == 0 {
		return true
	}
	if p.left != 0 {
		p.left--
		return true
	}
	p.left = j.ri - 1
	if r := p.r; r != nil {
		if p.eobrun != 0 || !r.align() || r.pos+2 > len(r.b) || r.b[r.pos] != 0xff || r.b[r.pos+1] != 0xd0+p.rst {
			return false
		}
		r.pos += 2
	} else {
		if p.s.se != 0 {
			p.flushEOB(&j.ac[p.s.ta[0]])
		}
		p.w.align(j.pad)
		p.w.out.u8(0xff)
		p.w.out.u8(0xd0 + p.rst)
	}
	p.rst = (p.rst + 1) & 7
	p.eobrun = 0
	p.pred = [4]int32{}
	return true
}

// runScan reads (r) or writes (w) one scan.
func (j *jpeg) runScan(s *jpegScan, r *jpegReader, w *jpegWriter) bool {
	p := &jpegPass{j: j, s: s, r: r, w: w, left: j.ri}
	if s.n == 1 {
		c := &j.c[s.ci[0]]
		for y := range c.rh {
			c.need((y + 1) * c.bw)
			for x := range c.rw {
				if !p.restart() || !p.block(0, c.block(y*c.bw+x)) {
					return false
				}
			}
		}
	} else {
		for my := range j.mcuy {
			for _, ci := range s.ci[:s.n] {
				c := &j.c[ci]
				c.need((my + 1) * c.v * c.bw)
			}
			for mx := range j.mcux {
				if !p.restart() {
					return false
				}
				for k, ci := range s.ci[:s.n] {
					c := &j.c[ci]
					for v := range c.v {
						for h := range c.h {
							if !p.block(k, c.block((my*c.v+v)*c.bw+mx*c.h+h)) {
								return false
							}
						}
					}
				}
			}
		}
	}
	if r != nil {
		return p.eobrun == 0 && r.align()
	}
	if s.se != 0 {
		p.flushEOB(&j.ac[s.ta[0]])
	}
	w.align(j.pad)
	return true
}

// ---------- markers ----------

const (
	jpegBad  = iota // unsupported
	jpegFine        // understood
	jpegSOS         // a scan starts
)

// segment handles one marker segment (b: after the marker, up to the segment's end).
func (j *jpeg) segment(marker int, b []byte, s *jpegScan, org int) int {
	n := len(b)
	switch {
	case marker == 0xdb:
		for i := 0; i < n; {
			t, wide := b[i]&15, int(b[i]>>4)
			i++
			if t > 3 || wide > 1 || i+64*(wide+1) > n {
				return jpegBad
			}
			for k := range 64 {
				if wide != 0 {
					j.q[t][zz[k]] = uint16(be16(b[i:]))
				} else {
					j.q[t][zz[k]] = uint16(b[i])
				}
				i += wide + 1
			}
		}
		return jpegFine
	case marker == 0xc4:
		for i := 0; i < n; {
			t, cls, total := b[i]&15, b[i]>>4, 0
			if t > 3 || cls > 1 || i+17 > n {
				return jpegBad
			}
			h := &j.dc[t]
			if cls != 0 {
				h = &j.ac[t]
			}
			h.bits[0] = 0
			for l := 1; l <= 16; l++ {
				h.bits[l] = b[i+l]
				total += int(b[i+l])
			}
			i += 17
			if total > 256 || i+total > n {
				return jpegBad
			}
			h.val = [256]uint8{}
			copy(h.val[:], b[i:i+total])
			i += total
			if !h.build() {
				return jpegBad
			}
		}
		return jpegFine
	case marker == 0xdd:
		if n != 2 {
			return jpegBad
		}
		j.ri = int(be16(b))
		return jpegFine
	case marker >= 0xc0 && marker <= 0xc2:
		return j.frame(marker, b, org)
	case marker == 0xda:
		return j.startScan(b, s)
	case (marker >= 0xc3 && marker <= 0xcf) || marker == 0xdc:
		return jpegBad // other SOF types: lossless, hierarchical, arithmetic coding; DNL
	case marker >= 0xc0:
		return jpegFine
	}
	return jpegBad
}

func (j *jpeg) frame(marker int, b []byte, org int) int {
	n := len(b)
	if j.nc != 0 || n < 6 || b[0] != 8 {
		return jpegBad
	}
	j.prog = marker == 0xc2
	j.h, j.w = int(be16(b[1:])), int(be16(b[3:]))
	nc := int(b[5])
	if j.w == 0 || j.h == 0 || nc < 1 || nc > 4 || n != 6+3*nc {
		return jpegBad
	}
	j.hmax, j.vmax = 1, 1
	for i := range nc {
		c := &j.c[i]
		c.id, c.h, c.v, c.tq = int(b[6+3*i]), int(b[7+3*i]>>4), int(b[7+3*i]&15), int(b[8+3*i])
		if c.h < 1 || c.h > 4 || c.v < 1 || c.v > 4 || c.tq > 3 {
			return jpegBad
		}
		j.hmax, j.vmax = max(j.hmax, c.h), max(j.vmax, c.v)
	}
	mw, mh := 8*j.hmax, 8*j.vmax
	j.mcux, j.mcuy = (j.w+mw-1)/mw, (j.h+mh-1)/mh
	blocks := uint64(0)
	for i := range nc {
		c := &j.c[i]
		c.bw, c.bh = j.mcux*c.h, j.mcuy*c.v
		c.rw = ((j.w*c.h+j.hmax-1)/j.hmax + 7) / 8
		c.rh = ((j.h*c.v+j.vmax-1)/j.vmax + 7) / 8
		blocks += uint64(c.bw) * uint64(c.bh)
	}
	// fewer than two bits per block are not plausible; this bounds the decoder's memory and time
	if blocks*128 > uint64(org)*512+1<<20 || blocks*128 > j.maxCoef {
		return jpegBad
	}
	j.coefBytes = blocks * 128
	j.nc = nc
	return jpegFine
}

func (j *jpeg) startScan(b []byte, s *jpegScan) int {
	if j.nc == 0 || len(b) < 6 || b[0] < 1 || b[0] > 4 || len(b) != 4+2*int(b[0]) {
		return jpegBad
	}
	*s = jpegScan{n: int(b[0])}
	units := 0
	for i := range s.n {
		k := 0
		for k < j.nc && j.c[k].id != int(b[1+2*i]) {
			k++
		}
		if k == j.nc {
			return jpegBad
		}
		for _, x := range s.ci[:i] {
			if x == k {
				return jpegBad
			}
		}
		s.ci[i], s.td[i], s.ta[i] = k, int(b[2+2*i]>>4), int(b[2+2*i]&15)
		if s.td[i] > 3 || s.ta[i] > 3 {
			return jpegBad
		}
		units += j.c[k].h * j.c[k].v
	}
	if s.n > 1 && units > 10 {
		return jpegBad
	}
	t := b[1+2*s.n:]
	s.ss, s.se, s.ah, s.al = int(t[0]), int(t[1]), int(t[2]>>4), int(t[2]&15)
	if !j.prog {
		if s.ss != 0 || s.se != 63 || s.ah != 0 || s.al != 0 {
			return jpegBad
		}
	} else if s.ss > s.se || s.se > 63 || s.al > 13 || (s.ah != 0 && s.ah != s.al+1) || (s.ss == 0 && s.se != 0) || (s.ss != 0 && s.n > 1) {
		return jpegBad
	}
	for i := range s.n {
		if (s.ss == 0 && s.ah == 0 && !j.dc[s.td[i]].ok) || (s.se != 0 && !j.ac[s.ta[i]].ok) {
			return jpegBad
		}
	}
	return jpegSOS
}

// jpegParse parses the JPEG starting at b. It returns nil if it is not one we
// can rebuild exactly. head receives everything but the entropy coded data.
// used is the number of bytes covered; after a failure it tells how much was read.
func jpegParse(b []byte) (j *jpeg, head []byte, used int) {
	n := len(b)
	if n < 4 || b[0] != 0xff || b[1] != 0xd8 || b[2] != 0xff {
		return nil, nil, 0
	}
	j = &jpeg{maxCoef: 1 << 30}
	pad, scans, p := -1, 0, 2
	head = append(head, b[:2]...)
	for {
		if p+2 > n || b[p] != 0xff {
			break
		}
		m := int(b[p+1])
		if m == 0xd9 {
			if scans == 0 {
				break
			}
			head = append(head, b[p:p+2]...)
			j.pad = pad
			if pad < 0 {
				j.pad = 1
			}
			j.complete()
			return j, head, p + 2
		}
		if m == 0xff || m < 0xc0 || (m >= 0xd0 && m <= 0xd8) || p+4 > n {
			break
		}
		l := int(be16(b[p+2:]))
		if l < 2 || p+2+l > n {
			break
		}
		var s jpegScan
		r := j.segment(m, b[p+4:p+2+l], &s, n)
		if r == jpegBad {
			break
		}
		head = append(head, b[p:p+2+l]...)
		p += 2 + l
		if r == jpegSOS {
			jr := jpegReader{b: b, pos: p, pad: pad}
			scans++
			fine := scans <= jpegMaxScans && j.runScan(&s, &jr, nil)
			p, pad = jr.pos, jr.pad
			if !fine {
				break
			}
		}
	}
	return nil, nil, p
}

// complete makes sure that every block of every component exists.
func (j *jpeg) complete() {
	for i := range j.c[:j.nc] {
		c := &j.c[i]
		c.need(c.bw * c.bh)
	}
}

// walk goes over the header bytes b; if out is given, it runs every scan.
func (j *jpeg) walk(b []byte, org int, out *buf) {
	n, p, scans := len(b), 2, 0
	if n < 4 {
		corrupt()
	}
	if out != nil {
		out.put(b[:2])
	}
	for {
		if p+2 > n || b[p] != 0xff {
			corrupt()
		}
		m := int(b[p+1])
		if m == 0xd9 {
			if p+2 != n {
				corrupt()
			}
			if out != nil {
				out.put(b[p : p+2])
			}
			return
		}
		if p+4 > n {
			corrupt()
		}
		l := int(be16(b[p+2:]))
		if l < 2 || p+2+l > n {
			corrupt()
		}
		var s jpegScan
		r := jpegFine
		if out == nil || m < 0xc0 || m > 0xc2 {
			r = j.segment(m, b[p+4:p+2+l], &s, org)
		}
		if r == jpegSOS {
			scans++
		}
		if r == jpegBad || scans > jpegMaxScans {
			corrupt()
		}
		if out != nil {
			out.put(b[p : p+2+l])
		}
		p += 2 + l
		if r == jpegSOS && out != nil {
			j.runScan(&s, nil, &jpegWriter{out: out})
		}
	}
}

// jpegFromHeader prepares decoding from the header bytes. org: size of the
// original file; maxCoef: most memory the coefficients may take.
func jpegFromHeader(head []byte, org, pad int, maxCoef uint64) *jpeg {
	j := &jpeg{pad: pad, maxCoef: maxCoef}
	j.walk(head, org, nil)
	if j.nc == 0 {
		corrupt()
	}
	j.complete()
	return j
}

// write rebuilds the file.
func (j *jpeg) write(head []byte, out *buf) {
	// tables may be redefined between scans: replay them from the start
	for i := range 4 {
		j.dc[i].ok, j.ac[i].ok = false, false
	}
	j.ri = 0
	j.walk(head, 0, out)
}

// ---------- coefficient model ----------

const (
	jN    = 7 // contexts per decision
	jBits = 16
	jSel  = 64
)

type jpegCtx [jN]uint32

type jpegModel struct {
	c     *rc
	t     [jN][1 << jBits]uint32 // probability, count << 16
	w     [jSel][jN + 1]int32
	h, hs jpegCtx // context hashes: magnitude, sign
	low   [16][16]prob
}

var jpegRate = [64]uint16{ // the first 33 are used
	32768, 21845, 16384, 13107, 10923, 9362, 8192, 7282, 6554, 5958, 5461, 5041, 4681, 4369, 4096, 3855, 3641,
	3449, 3277, 3121, 2979, 2849, 2731, 2621, 2521, 2427, 2341, 2260, 2185, 2114, 2048, 1986, 700}

func (m *jpegModel) bit(h *jpegCtx, node uint32, sel int, bit int) int {
	var q [jN]*uint32
	var x [jN]int32
	w := &m.w[sel&(jSel-1)]
	s := int32(0)
	node *= 0x9E3779B1
	for i := range q {
		c := &m.t[i][(h[i]+node)*0x2545F491>>(32-jBits)]
		q[i] = c
		v := stretch16(uint16(*c))
		if n := int32(*c >> 16); n <= 2 {
			v = v * n >> 2
		}
		x[i] = v
		s += w[i] * v >> 10
	}
	s += w[jN] * 64 >> 10
	p := squash14(s)
	bit = m.c.bit(uint32(min(max(p, 24), 65512)), bit)
	y := -int32(bit) & 65535
	e := (y - p) * 700 >> 10
	for i, c := range q {
		w[i] = min(max(w[i]+(x[i]*e+8192)>>14, -(1<<19)), 1<<19)
		pr, n := int32(*c&65535), *c>>16
		pr += (y - pr) * int32(jpegRate[n&63]) >> 16
		if n < 32 {
			n++
		}
		*c = uint32(pr)&65535 | n<<16
	}
	w[jN] = min(max(w[jN]+(64*e+8192)>>14, -(1<<19)), 1<<19)
	return bit
}

func (h *jpegCtx) set(i int, a, b, c, d uint32) {
	h[i] = (((a*0x2F0B4C47^b)*0x3D4D51CB^c)*0x5BD1E995^d)*0x2C9277B5 + uint32(i)
}
func (m *jpegModel) tree(nbits, sel, v int) int {
	r := 1
	for b := nbits - 1; b >= 0; b-- {
		r = r*2 + m.bit(&m.h, uint32(r)+64, sel, v>>b&1)
	}
	return r - 1<<nbits
}

// value codes a number; every decision family fam (0..7) has its own mixer weights.
func (m *jpegModel) value(fam int, v int32) int32 {
	f := fam * 8
	if m.bit(&m.h, 0, f, b2i(v != 0)) == 0 {
		return 0
	}
	neg := m.bit(&m.hs, 1, f+1, b2i(v < 0))
	u := mag(v)
	n, k := 0, bits.Len32(u)-1 // u = 1..65535
	for n < 15 && m.bit(&m.h, 2+uint32(n), f+2+min(n, 3), b2i(k > n)) != 0 {
		n++
	}
	r := uint32(1)
	for b := n - 1; b >= 0; b-- {
		bit := int(u >> b & 1)
		if b >= n-2 {
			bit = m.bit(&m.h, 20+uint32(n)*4+r&3, f+6+b2i(b < n-1), bit)
		} else {
			bit = m.c.prob(&m.low[n][b], bit)
		}
		r = r*2 + uint32(bit)
	}
	if neg != 0 {
		return -int32(r)
	}
	return int32(r)
}

func mag(v int32) uint32 { return uint32(abs32(v)) }

var jpegBuckets = [14]uint32{1, 2, 3, 4, 5, 7, 10, 15, 23, 36, 60, 110, 250, 700}

func bucketOf(v uint32) uint32 { // 0 1 2 3 4 5-6 7-9 10-14 15-22 ...
	k := uint32(0)
	for _, l := range jpegBuckets {
		if v < l {
			break
		}
		k++
	}
	return k
}
func sgn(v int32) uint32 {
	if v > 0 {
		return 1
	}
	if v < 0 {
		return 2
	}
	return 0
}

// edgePredict: pixels should continue across the edge to the block above (or
// to the left). It predicts a coefficient of the first row (column) from the
// rest of its column (row).
func edgePredict(b, nb *jpegBlock, q *[64]uint16, k, step int) int32 {
	s := int64(0)
	for i := 1; i < 8; i++ {
		x := (k + i*step) & 63
		v := int64(nb[x])
		if i&1 != 0 {
			v = -v
		}
		s += (v - int64(b[x])) * int64(q[x])
	}
	return int32(int64(nb[k])*int64(q[k]) + s*181>>7)
}
func divRound(a int64, q int32) int32 {
	d := int64(q)
	if a >= 0 {
		return int32((a + d/2) / d)
	}
	return int32(-((-a + d/2) / d))
}

var jpegZero jpegBlock

func (j *jpeg) codeComponent(m *jpegModel, ci int) {
	c := &j.c[ci]
	dec := m.c.mode == rcDec
	bw := c.bw
	q := j.q[c.tq]
	for i := range q {
		q[i] = max(q[i], 1)
	}
	// a component with the same layout, coded before, is a good hint (Cb for Cr)
	var other *jpegComp
	if ci != 0 && j.c[ci-1].bw == c.bw && j.c[ci-1].bh == c.bh {
		other = &j.c[ci-1]
	}
	cnt, res := make([]uint8, bw*2+2), make([]uint8, bw*2+2) // two rows: interior count, DC error
	var inner [49]uint8
	ni := 0
	for _, z := range zz {
		if z>>3 != 0 && z&7 != 0 {
			inner[ni] = z
			ni++
		}
	}
	cc := uint32(min(ci, 2))
	h, hs := &m.h, &m.hs

	for y := range c.bh {
		for x := range bw {
			at := y*bw + x
			b, A, L, AL, O := c.block(at), &jpegZero, &jpegZero, &jpegZero, &jpegZero
			now, old := (y&1)*bw, (^y&1)*bw
			var cA, cL, cAL uint32
			if y > 0 {
				A = c.block(at - bw)
				cA = uint32(cnt[old+x])
			}
			if x > 0 {
				L = c.block(at - 1)
				cL = uint32(cnt[now+x-1])
			}
			cAR, avg := cA, cA+cL
			if y > 0 && x > 0 {
				AL = c.block(at - bw - 1)
				cAL = uint32(cnt[old+x-1])
				avg = (cA + cL + 1) / 2
			}
			if y > 0 && x+1 < bw {
				cAR = uint32(cnt[old+x+1])
			}
			cO := uint32(0)
			if other != nil {
				O = other.block(at)
				for _, z := range inner {
					if O[z&63] != 0 {
						cO++
					}
				}
			}

			// 1. how many of the 7x7 high frequencies are used?
			nz := 0
			if !dec {
				for _, z := range inner {
					if b[z&63] != 0 {
						nz++
					}
				}
			}
			h.set(0, 1, cc, avg, 0)
			h.set(1, 2, cc, cA, cL)
			h.set(2, 3, cc, bucketOf(cA), bucketOf(cAR))
			h.set(3, 4, cc, cO, bucketOf(avg))
			h.set(4, 5, cc, bucketOf(cAL), bucketOf(avg)<<4|bucketOf(cAR))
			h.set(5, 6, cc, (cA+cL+cAL+cAR)/2, 0)
			h.set(6, 7, cc, cL, bucketOf(cO))
			nz = m.tree(6, 56, nz)
			if nz > 49 {
				corrupt()
			}
			cnt[now+x] = uint8(nz)
			nzb := bucketOf(uint32(nz))

			// 2. those coefficients
			p1, p2 := uint32(0), uint32(0)
			for k, left := 0, nz; k < 49 && left != 0; k++ {
				z := int(inner[k] & 63)
				a, l, al, ot := mag(int32(A[z])), mag(int32(L[z])), mag(int32(AL[z])), mag(int32(O[z]))
				// already coded neighbours inside this block (the first row and column come later)
				var bl, bu, bd int32
				if z&7 > 1 {
					bl = int32(b[z-1])
				}
				if z > 15 {
					bu = int32(b[z-8])
					if z&7 > 1 {
						bd = int32(b[z-9])
					}
				}
				near, in := (a*13+l*13+al*6+8)/16, mag(bl)+mag(bu)
				leftB, pos := uint32(left), cc<<6|uint32(k)
				if left > 12 {
					leftB = 12 + uint32(left)/8
				}
				nearB := bucketOf(near)
				h.set(0, pos, 10, leftB, nearB)
				h.set(1, pos, 11, min(a, 15), min(l, 15))
				h.set(2, pos, 12, leftB, bucketOf(p1)<<4|bucketOf(p2))
				h.set(3, pos, 13, bucketOf(in), nearB)
				h.set(4, pos, 14, bucketOf(ot), nearB<<4|min(leftB, 7))
				h.set(5, cc, 15, uint32(left)<<6|uint32(49-k), bucketOf(near+p1))
				h.set(6, pos, 16, nzb, bucketOf(in+p1+p2))
				sn := sgn(int32(A[z]))*3 + sgn(int32(L[z]))
				hs.set(0, pos, 20, sn, 0)
				hs.set(1, pos, 21, sn, sgn(int32(O[z])))
				hs.set(2, pos, 22, sn, sgn(int32(AL[z])))
				hs.set(3, pos, 23, sn, sgn(bl)*3+sgn(bu))
				hs.set(4, pos, 24, sn, sgn(bd))
				hs.set(5, pos, 25, sn, uint32(k)%7)
				hs.set(6, cc, 26, sn, uint32(k)%7)
				v := m.value(0, int32(b[z]))
				if dec {
					b[z] = int16(v)
				}
				if v != 0 {
					left--
				}
				p2, p1 = p1, mag(v)
			}

			// 3. first row and first column, predicted from the neighbour they touch
			for dir := range 2 {
				step, across, N, M, have := 1, 8, A, L, y > 0 // row 0, touches the block above
				if dir == 1 {
					step, across, N, M, have = 8, 1, L, A, x > 0
				}
				n := 0
				var nN, nM, nO uint32
				for k := step; k < 8*step; k += step {
					if !dec && b[k&63] != 0 {
						n++
					}
					if N[k&63] != 0 {
						nN++
					}
					if M[k&63] != 0 {
						nM++
					}
					if O[k&63] != 0 {
						nO++
					}
				}
				base := cc<<1 | uint32(dir)
				h.set(0, base, 30, nN, nM)
				h.set(1, base, 31, nN, nzb)
				h.set(2, base, 32, nM, nzb)
				h.set(3, base, 33, nO, nN)
				h.set(4, base, 34, nN+nM, nzb)
				h.set(5, base, 35, nzb, avg)
				h.set(6, base, 36, nzb, 0)
				n = m.tree(3, 57+dir, n)
				for k, left := 1, n; k < 8 && left != 0; k++ {
					z := k * step
					pr := int32(0)
					if have {
						pr = divRound(int64(edgePredict(b, N, &q, z, across)), int32(q[z]))
					}
					pb, sp, pos := bucketOf(mag(pr)), sgn(pr), base<<3|uint32(k)
					near, prev := (mag(int32(A[z]))+mag(int32(L[z]))+1)/2, uint32(0)
					if k > 1 {
						prev = mag(int32(b[z-step]))
					}
					nearB, prevB := bucketOf(near), bucketOf(prev)
					h.set(0, pos, 40, uint32(left), pb)
					h.set(1, pos, 41, nearB, pb)
					h.set(2, pos, 42, uint32(left), nearB<<4|prevB)
					h.set(3, pos, 43, pb, bucketOf(mag(int32(O[z]))))
					h.set(4, pos, 44, min(mag(pr), 40), uint32(b2i(left > 3)))
					h.set(5, pos, 45, nzb, nearB<<4|prevB)
					h.set(6, base, 46, uint32(b2i(left == 8-k)), pb<<4|prevB)
					sN, sO := sgn(int32(N[z]))<<4|pb, sgn(int32(O[z]))<<4|uint32(b2i(pb > 3))
					hs.set(0, base, 50, sp, pb)
					hs.set(1, pos, 51, sp, pb)
					hs.set(2, base, 52, sp, sN)
					hs.set(3, pos, 53, sp, sN)
					hs.set(4, base, 54, sp, sO)
					hs.set(5, pos, 55, sp, sO)
					hs.set(6, base, 56, sp, 0)
					v := m.value(1+dir, int32(b[z]))
					if dec {
						b[z] = int16(v)
					}
					if v != 0 {
						left--
					}
				}
			}

			// 4. DC: average brightness, from both edges
			var pa, pl int32
			rA, rL := uint32(15), uint32(15)
			if y > 0 {
				pa = edgePredict(b, A, &q, 0, 8)
				rA = uint32(res[old+x])
			}
			if x > 0 {
				pl = edgePredict(b, L, &q, 0, 1)
				rL = uint32(res[now+x-1])
			}
			sum, gap, q0 := int64(pa)+int64(pl), uint32(15), int32(q[0])
			if y > 0 && x > 0 {
				sum /= 2
				gap = bucketOf(mag(divRound(int64(pa)-int64(pl), q0)))
			}
			pred := min(max(divRound(sum, q0), -32768), 32767) // keeps the difference below 65536
			h.set(0, cc, 60, gap, 0)
			h.set(1, cc, 61, rA, rL)
			h.set(2, cc, 62, gap, nzb)
			h.set(3, cc, 63, gap, rA+rL)
			h.set(4, cc, 64, nzb, rA+rL)
			h.set(5, cc, 65, bucketOf(mag(int32(b[1]))+mag(int32(b[8]))), gap)
			h.set(6, cc, 66, 0, 0)
			dA := uint32(0)
			if y > 0 {
				dA = sgn(pa - pred*q0)
			}
			hs.set(0, cc, 70, gap, 0)
			hs.set(1, cc, 71, gap, nzb)
			hs.set(2, cc, 72, gap, 0)
			hs.set(3, cc, 73, dA, nzb)
			hs.set(4, cc, 74, dA, 0)
			hs.set(5, cc, 75, 0, nzb)
			hs.set(6, cc, 76, 0, 0)
			d := m.value(3, int32(b[0])-pred)
			if dec {
				v := int64(pred) + int64(d)
				if v > 32767 || v < -32768 {
					corrupt()
				}
				b[0] = int16(v)
			}
			res[now+x] = uint8(bucketOf(mag(d)))
		}
	}
}

// code moves the coefficients through the arithmetic coder, in either direction.
func (j *jpeg) code(c *rc) {
	m := &jpegModel{c: c}
	for i := range m.t {
		for k := range m.t[i] {
			m.t[i][k] = 32768
		}
	}
	for i := range m.w {
		for k := range jN {
			m.w[i][k] = 65536 / 4
		}
	}
	for i := range m.low {
		probInit(m.low[i][:])
	}
	for i := range j.nc {
		j.codeComponent(m, i)
	}
}
