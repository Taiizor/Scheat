package scheat

// The recompression layer: finds compressed streams inside the data (ZIP, PDF,
// PNG, gzip, JPEG, GIF, base64 ...), replaces them by their uncompressed
// content, and records how to rebuild every one of them bit for bit.
// Counterpart of c/src/recompress.c.

import (
	"bytes"
	"encoding/binary"
	"hash/crc32"
	"sync/atomic"
)

const (
	kDeflate = iota
	kZlib
	kPNG
	kJPEG
	kGIF
	kBase64
	kCount

	minRaw    = 32
	batchWork = 2 << 20 // streams are processed in parallel batches of this much work
)

type stream struct {
	org, orglen int    // place in the original data
	n           int    // size of the replacement in the output
	comp        int    // deflate: size of the bare stream
	scratch     uint64 // extra memory needed to rebuild it
	raw         []byte // the replacement (compressing) or the rebuilt bytes (decompressing)
	off         int    // decompressing: place of the replacement in t
	a           int    // IDAT size, JPEG size, base64 line length
	row, bpp    int
	hrow, hbpp  int // compressing only: pixels without PNG filters
	kind        uint8
	wbits       uint8
	preset      uint8
	cmf, flg    uint8
	p           uint8 // JPEG fill bit, GIF code size, base64 line ending
	ok          bool
	newbatch    bool
}

// batch is a run of streams, s[i0:i1], that share their statistics.
type batch struct {
	i0, i1 int
	data   []byte // what is needed to rebuild the streams
}

// ---------- PNG ----------

func paeth(a, b, c byte) byte {
	p := int(a) + int(b) - int(c)
	x, y, z := p-int(a), p-int(b), p-int(c)
	x, y, z = max(x, -x), max(y, -y), max(z, -z)
	if x <= y && x <= z {
		return a
	}
	if y <= z {
		return b
	}
	return c
}

// pngRow applies the prediction of filter type f to one row: dst = src + p
// (undoing the filter) or dst = src - p. The prediction is made from the plain
// pixels: px is this row (dst or src), up the row above.
func pngRow(f byte, dst, src, px, up []byte, bpp int, undo bool) {
	for x, v := range src {
		var a, b, c byte
		if x >= bpp {
			a, c = px[x-bpp], up[x-bpp]
		}
		b = up[x]
		p := byte(0)
		switch f {
		case 1:
			p = a
		case 2:
			p = b
		case 3:
			p = byte((int(a) + int(b)) / 2)
		case 4:
			p = paeth(a, b, c)
		}
		if undo {
			dst[x] = v + p
		} else {
			dst[x] = v - p
		}
	}
}

// pngUnfilter turns scanlines (filter type + filtered bytes) into all filter
// types, then plain pixels. It returns nil if there is an unknown filter type.
func pngUnfilter(raw []byte, row, bpp int) []byte {
	h := len(raw) / (row + 1)
	for y := range h {
		if raw[y*(row+1)] > 4 {
			return nil
		}
	}
	o, up := make([]byte, len(raw)), make([]byte, row)
	for y := range h {
		line := raw[y*(row+1):][:row+1]
		px := o[h+y*row:][:row]
		o[y] = line[0]
		pngRow(line[0], px, line[1:], px, up, bpp, true)
		up = px
	}
	return o
}
func pngRefilter(t []byte, row, bpp int) []byte {
	h := len(t) / (row + 1)
	o, up := make([]byte, len(t)), make([]byte, row)
	for y := range h {
		line := o[y*(row+1):][:row+1]
		px := t[h+y*row:][:row]
		line[0] = t[y]
		pngRow(t[y], line[1:], px, px, up, bpp, false)
		up = px
	}
	return o
}

// pngGather joins the consecutive IDAT chunks at p. They must be equally long,
// except for the last one. seen: bytes looked at.
func pngGather(b []byte, p int) (z []byte, end, chunk, seen int) {
	first := be32(b[p:])
	last, q := first, p
	for q+12 <= len(b) && string(b[q+4:q+8]) == "IDAT" {
		l := be32(b[q:])
		seen = q - p + 12
		if uint64(l) > uint64(len(b)-q-12) || l == 0 || (q > p && last != first) || l > first {
			return nil, 0, 0, seen
		}
		n := int(l)
		seen += n
		if crc32.ChecksumIEEE(b[q+4:q+8+n]) != be32(b[q+8+n:]) {
			return nil, 0, 0, seen
		}
		last = l
		q += 12 + n
	}
	if q == p {
		return nil, 0, 0, seen
	}
	z = make([]byte, 0, q-p)
	for a := p; a < q; {
		n := int(be32(b[a:]))
		z = append(z, b[a+8:a+8+n]...)
		a += 12 + n
	}
	return z, q, int(first), seen
}

// ---------- PDF ----------

func pdfNum(b []byte, key string) int {
	at := bytes.Index(b, []byte(key))
	if at < 0 || at+len(key) >= len(b) {
		return 0
	}
	b = b[at+len(key):]
	for len(b) > 0 && b[0] == ' ' {
		b = b[1:]
	}
	v := 0
	for ; len(b) > 0 && b[0] >= '0' && b[0] <= '9' && v < 100000; b = b[1:] {
		v = v*10 + int(b[0]) - '0'
	}
	return v
}

// pdfImage: an image XObject tells its size in the dictionary in front of the stream.
func pdfImage(b []byte, at int, s *stream) {
	from := max(at-1500, 0)
	for i := at; i > from+3; i-- {
		if string(b[i-3:i]) == "obj" {
			from = i
			break
		}
	}
	w, h := pdfNum(b[from:at], "/Width"), pdfNum(b[from:at], "/Height")
	if w == 0 || h == 0 {
		return
	}
	for _, p := range [3]int{1, 3, 4} {
		if int64(w*p)*int64(h) == int64(s.n) {
			s.hrow, s.hbpp = w*p, p
			return
		}
		if int64(w*p+1)*int64(h) == int64(s.n) {
			s.row, s.bpp = w*p, p
			return
		}
	}
}

// ---------- base64 ----------

const b64Chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"

var b64Val = func() (t [256]int8) { // -1: not a base64 character
	for i := range t {
		t[i] = -1
	}
	for i := range len(b64Chars) {
		t[b64Chars[i]] = int8(i)
	}
	return t
}()

// b64Len is the encoded size of n bytes.
func b64Len(n, line int, crlf bool) int {
	c := (n + 2) / 3 * 4
	if line != 0 && c != 0 {
		c += (c - 1) / line * (1 + b2i(crlf))
	}
	return c
}
func b64Encode(s []byte, line int, crlf bool, out *buf) {
	out.need(b64Len(len(s), line, crlf))
	o, col := out.b, 0
	for i := 0; i < len(s); i += 3 {
		v := uint32(s[i]) << 16
		left := len(s) - i
		if left > 1 {
			v |= uint32(s[i+1]) << 8
		}
		if left > 2 {
			v |= uint32(s[i+2])
		}
		for k := range 4 {
			if line != 0 && col == line {
				if crlf {
					o = append(o, '\r')
				}
				o = append(o, '\n')
				col = 0
			}
			if k > left {
				o = append(o, '=')
			} else {
				o = append(o, b64Chars[v>>(18-6*k)&63])
			}
			col++
		}
	}
	out.b = o
}

// variety counts how many different byte values it has seen.
type variety struct {
	seen  [8]uint32
	kinds int
}

func (d *variety) add(b []byte) {
	for _, x := range b {
		if m := uint32(1) << (x & 31); d.seen[x>>5]&m == 0 {
			d.seen[x>>5] |= m
			d.kinds++
		}
	}
}

// b64Find recognises text at b[i] that is certainly base64: long, varied,
// regular lines. It fills s, including the decoded data. seen: characters looked at.
func b64Find(b []byte, i int, s *stream) (seen int, ok bool) {
	n, p := len(b), i
	var d variety
	for p < n && b64Val[b[p]] >= 0 {
		p++
	}
	line, crlf := p-i, false
	seen = line
	if line < 60 {
		return seen, false
	}
	d.add(b[i:min(p, i+512)])
	if line >= 256 || (p < n && b[p] == '=') {
		if line < 256 {
			return seen, false
		}
		line = 0
	} else {
		if line > 128 || line%4 != 0 {
			return seen, false
		}
		crlf = p+1 < n && b[p] == '\r' && b[p+1] == '\n'
		if !crlf && !(p < n && b[p] == '\n') {
			return seen, false
		}
		for p < n { // further lines
			q := p + 1 + b2i(crlf)
			if p >= i+1024 && d.kinds < 40 { // `kinds` is final: lists of hashes and the like
				return seen, false
			}
			if crlf {
				if !(p+1 < n && b[p] == '\r' && b[p+1] == '\n') {
					break
				}
			} else if b[p] != '\n' {
				break
			}
			r := q
			for r < n && r < q+line && b64Val[b[r]] >= 0 {
				r++
			}
			if r == q {
				break
			}
			if p < i+1024 {
				d.add(b[q:r])
			}
			p = r
			seen = p - i
			if r < q+line {
				break
			}
		}
	}
	if d.kinds < 40 {
		return seen, false
	}
	// padding, then whole groups of four only
	end := p
	for end < n && b[end] == '=' && end < p+2 {
		end++
	}
	chars := 0
	for _, x := range b[i:end] {
		if x != '\r' && x != '\n' {
			chars++
		}
	}
	if chars%4 != 0 || chars < 256 {
		return seen, false
	}
	o := make([]byte, 0, chars/4*3+1)
	acc, cnt := uint32(0), 0
	for _, x := range b[i:p] {
		v := b64Val[x]
		if v < 0 {
			continue
		}
		acc = acc<<6 | uint32(v)
		if cnt++; cnt == 4 {
			o = append(o, byte(acc>>16), byte(acc>>8), byte(acc))
			cnt, acc = 0, 0
		}
	}
	switch cnt {
	case 1:
		return seen, false
	case 2:
		o = append(o, byte(acc>>4))
	case 3:
		o = append(o, byte(acc>>10), byte(acc>>2))
	}
	if b64Len(len(o), line, crlf) != end-i {
		return seen, false
	}
	var again buf
	if b64Encode(o, line, crlf, &again); !bytes.Equal(again.b, b[i:end]) {
		return seen, false
	}
	s.raw, s.n, s.a, s.p, s.org, s.orglen = o, len(o), line, uint8(b2i(crlf)), i, end-i
	return seen, true
}

// ---------- finding streams ----------

func zlibHeaderAt(h []byte) bool {
	return h[0]&15 == 8 && h[0]>>4 < 8 && (uint32(h[0])<<8|uint32(h[1]))%31 == 0 && h[1]&32 == 0
}

// scanStreams finds the streams in b. Failed attempts are normal, but crafted
// data must not make them quadratic: after a budget proportional to the input is used up,
// only the streams found so far count.
//
// Streams may start in parts only: in later passes, in what the pass before has
// unpacked.
func scanStreams(b []byte, parts []span, maxOut int) (st []stream) {
	var (
		d       *df
		p       dfParsed
		n       = len(b)
		total   int
		b64From int // no base64 before this position
		ihdr    int
		gif     bool
		budget  = int64(n)*8 + 64<<20
	)
	for i := 0; total < maxOut && budget > 0; {
		for len(parts) > 0 && i >= parts[0].end {
			parts = parts[1:]
		}
		if len(parts) == 0 {
			break
		}
		if i = max(i, parts[0].a); i+8 >= n {
			break
		}
		s := stream{wbits: 15}
		q := 0 // start of a deflate stream
		from := b
		found := false
		t := b[i:]
		c0, c1 := t[0], t[1]

		if c0 == 0x89 && i+33 < n && string(t[:8]) == "\x89PNG\r\n\x1a\n" {
			ihdr = i + 16
		}
		if c0 == 'G' && string(t[:4]) == "GIF8" {
			gif = true
		}
		switch {
		case c0 == 'P' && c1 == 'K' && t[2] == 3 && t[3] == 4 && i+30 < n && t[8] == 8:
			q = i + 30 + int(le16(t[26:])) + int(le16(t[28:]))
			s.kind = kDeflate
		case c0 == 0x1f && c1 == 0x8b && t[2] == 8 && t[3] < 32 && i+18 < n: // gzip
			f := t[3]
			q = i + 10
			if f&4 != 0 {
				q += 2 + int(le16(b[q:]))
			}
			for k := byte(8); k <= 16; k *= 2 {
				if f&k != 0 {
					for q < n && b[q] != 0 {
						q++
					}
					q++
				}
			}
			if f&2 != 0 {
				q += 2
			}
			s.kind = kDeflate
		case t[4] == 'I' && string(t[4:8]) == "IDAT":
			z, end, size, seen := pngGather(b, i)
			if z == nil {
				budget -= int64(seen)
			} else if s.orglen, s.a = end, size; len(z) > 6 && zlibHeaderAt(z) {
				from, q, s.kind = z, 2, kPNG
			}
		case c0 == 0xff && c1 == 0xd8 && t[2] == 0xff:
			j, head, used := jpegParse(t)
			if j != nil && int64(used) < 1<<31 {
				s.kind = kJPEG
				s.scratch = j.coefBytes
				s.org, s.orglen, s.a = i, used, used
				s.p = uint8(j.pad)
				s.raw, s.n = head, len(head)
				found = true
			} else {
				budget -= int64(used)
			}
		case gif && c0 == 0x2c && i+11 < n: // GIF image descriptor
			w, ht, at := int(le16(t[5:])), int(le16(t[7:])), i+10
			if t[9]&128 != 0 {
				at += 3 << (t[9]&7 + 1)
			}
			var g gifParsed
			if w != 0 && at < n {
				if g, found = gifParse(b[at:], int(min(int64(maxOut-total), int64(w)*int64(ht)+1))); found {
					s.kind = kGIF
					s.org, s.orglen, s.n = at, g.used, len(g.px)
					s.p = uint8(g.bits)
					if t[9]>>6&1 == 0 { // not interlaced
						s.hrow, s.hbpp = w, 1
					}
					found = s.n >= minRaw
					g.used = 0 // too small to bother: costs next to nothing
				}
			}
			if !found {
				budget -= int64(g.used) + 64
			}
		case zlibHeaderAt(t):
			q = i + 2
			s.kind = kZlib
		}
		if !found && q == 0 && i >= b64From && b64Val[c0] >= 0 && (i == 0 || b64Val[b[i-1]] < 0) {
			k := 0
			for k < len(t) && k < 60 && b64Val[t[k]] >= 0 {
				k++
			}
			if k == 60 {
				seen := 0
				if seen, found = b64Find(b, i, &s); found {
					s.kind = kBase64
				} else { // the following lines would fail in the same way
					b64From = i + seen
				}
			}
			if !found && !zlibHeaderAt(t) {
				i++
				continue
			}
		}
		tried, valid := !found && q != 0 && q < len(from), false
		if tried {
			if d == nil {
				d = &df{}
			}
			valid = d.parse(&p, from[q:], maxOut-total)
		}
		if valid && len(p.raw) >= minRaw && p.used >= 24 {
			found = s.found(b, i, q, from, &p, ihdr)
		}
		if !found {
			if tried {
				budget -= int64(len(p.raw)) + 256
			}
			i++
			continue
		}
		st = append(st, s)
		total += s.n
		i = s.org + s.orglen
	}
	return st
}

// found completes s for the deflate stream p at from[q:]; i is where the scan stands.
func (s *stream) found(b []byte, i, q int, from []byte, p *dfParsed, ihdr int) bool {
	s.comp = p.used
	s.n = len(p.raw)
	end := q + p.used
	if s.kind == kDeflate {
		s.org, s.orglen = q, p.used
		return true
	}
	intact := end+4 <= len(from) && be32(from[end:]) == adler32(p.raw)
	s.cmf, s.flg = from[q-2], from[q-1]
	s.wbits = max(s.cmf>>4+8, 9)
	switch {
	case s.kind == kPNG:
		s.org = i
		s.orglen -= i
		if ihdr != 0 && b[ihdr+12] == 0 { // not interlaced: undo the scanline filters
			channels := [7]uint64{1, 0, 3, 1, 2, 0, 4}
			w, ht, depth, ct := uint64(be32(b[ihdr:])), uint64(be32(b[ihdr+4:])), uint64(b[ihdr+8]), b[ihdr+9]
			if ct < 7 && channels[ct] != 0 && w != 0 && ht != 0 && w < 1<<24 && depth <= 16 {
				bits := depth * channels[ct]
				if row := (w*bits + 7) / 8; (row+1)*ht == uint64(s.n) {
					s.row, s.bpp = int(row), int(max(bits/8, 1))
				}
			}
		}
		return intact && end+4 == len(from)
	case intact:
		s.org, s.orglen = q-2, p.used+6
		pdfImage(b, i, s)
		return true
	default:
		s.kind, s.wbits, s.org, s.orglen = kDeflate, 15, q, p.used
		return s.n >= 512
	}
}

// ---------- batches ----------

func (s *stream) work() int {
	if s.kind == kJPEG {
		return s.orglen * 8
	}
	return s.n
}
func makeBatches(s []stream) (b []batch) {
	for i := range s {
		if i == 0 || s[i].newbatch {
			b = append(b, batch{i0: i})
		}
		b[len(b)-1].i1 = i + 1
	}
	return b
}

type encodeState struct {
	c         *rc
	m, trial  *dfModel
	gm        *gifModel
	d         *df
	p         dfParsed
	last      int
	committed bool // the output of the batch was touched
}

// encode takes one stream apart and rebuilds it. Only if that gives the
// original bytes is it accepted (s.ok) and coded.
func (x *encodeState) encode(b []byte, s *stream) {
	org := b[s.org : s.org+s.orglen]
	switch s.kind {
	case kJPEG:
		j, head, used := jpegParse(org)
		if j == nil || used != len(org) {
			return
		}
		var out buf
		j.write(head, &out)
		if !bytes.Equal(out.b, org) {
			return
		}
		x.committed = true
		j.code(x.c)
		s.ok = true
		return
	case kGIF:
		g, ok := gifParse(org, s.n)
		if !ok {
			return
		}
		var out buf
		gifCode(newGifModel(), &rc{mode: rcDry}, g.px, g.bits, &g, &out)
		if !bytes.Equal(out.b, org) {
			return
		}
		x.committed = true
		gifCode(x.gm, x.c, g.px, g.bits, &g, nil)
		s.raw = g.px
		s.ok = true
		return
	}
	if x.d == nil {
		x.d = &df{}
	}
	src, p := org, &x.p
	switch s.kind {
	case kPNG:
		src, _, _, _ = pngGather(b[:s.org+s.orglen], s.org)
		src = src[2:]
	case kZlib:
		src = org[2:]
	}
	src = src[:s.comp]
	if !x.d.parse(p, src, s.n) {
		return
	}
	preset, wbits := x.d.guess(p, int(s.wbits), x.last), int(s.wbits)
	s.preset = uint8(preset)
	var w bitWriter
	*x.trial = *x.m
	dry := rc{mode: rcDry}
	x.d.code(x.trial, &dry, p.raw, preset, wbits, p, src, &w)
	if !bytes.Equal(w.out.b, src) {
		return
	}
	if dry.cost>>19 >= uint64(s.comp)*12/100+4 { // exact, but too expensive to be worth it
		return
	}
	x.last = preset
	x.committed = true
	x.d.code(x.m, x.c, p.raw, preset, wbits, p, src, nil)
	if s.row != 0 {
		s.raw = pngUnfilter(p.raw, s.row, s.bpp)
	}
	if s.raw == nil {
		s.row, s.bpp = 0, 0
		s.raw, p.raw = p.raw, nil
	}
	s.ok = true
}

// encodeBatch codes the streams s of one batch and returns its data.
func encodeBatch(b []byte, s []stream) []byte {
	x := &encodeState{c: newEncoder(), m: newDfModel(), trial: &dfModel{}, gm: newGifModel()}
	for i := range s {
		if s[i].kind == kBase64 {
			s[i].ok = true // checked when it was found
			continue
		}
		// a failing attempt only means that the stream is left alone,
		// unless something of it has already been written
		x.committed = false
		if err := protect(func() { x.encode(b, &s[i]) }); err != nil {
			s[i].ok = false
			if x.committed {
				fail(err)
			}
		}
	}
	x.c.finish()
	return x.c.out
}

// decoder is what the batches have in common while a layer is undone.
type decoder struct {
	t, out     []byte // the data of the layer and its result
	s          []stream
	maxScratch uint64
	// With one thread, the streams are rebuilt in their place in out: at is the
	// position in t, done the one in out. With several, every stream gets memory
	// of its own, and done only counts the bytes rebuilt so far.
	inPlace bool
	at      int
	done    atomic.Int64
}

// gap copies the unchanged data in front of t[to:].
func (d *decoder) gap(to int) {
	done := int(d.done.Load())
	if to-d.at > len(d.out)-done {
		corrupt()
	}
	copy(d.out[done:], d.t[d.at:to])
	d.done.Store(int64(done + to - d.at))
	d.at = to
}

func (d *decoder) batch(b *batch) {
	c, m := newDecoder(b.data), newDfModel()
	var gm *gifModel
	var state *df
	for i := b.i0; i < b.i1; i++ {
		s := &d.s[i]
		if d.inPlace {
			d.gap(s.off)
		}
		px, done := d.t[s.off:s.off+s.n], int(d.done.Load())
		if done >= len(d.out) || (s.row != 0 && uint64(s.n) > d.maxScratch) {
			corrupt()
		}
		// max keeps damaged data from using much more memory than the header promised
		out := buf{max: len(d.out) - done}
		if d.inPlace {
			out.b = d.out[done:done]
		}
		switch s.kind {
		case kBase64:
			b64Encode(px, s.a, s.p != 0, &out)
		case kJPEG:
			j := jpegFromHeader(px, s.a, int(s.p), d.maxScratch)
			j.code(c)
			j.write(px, &out)
		case kGIF:
			if gm == nil {
				gm = newGifModel()
			}
			gifCode(gm, c, px, int(s.p), nil, &out)
		default:
			if state == nil {
				state = &df{}
			}
			if s.row != 0 {
				px = pngRefilter(px, s.row, s.bpp)
			}
			w := bitWriter{out: out}
			if s.kind != kDeflate {
				w.out.put([]byte{s.cmf, s.flg})
			}
			state.code(m, c, px, int(s.preset), int(s.wbits), nil, nil, &w)
			if s.kind != kDeflate {
				w.out.put(binary.BigEndian.AppendUint32(nil, adler32(px)))
			}
			out = w.out
			if s.kind == kPNG {
				pngSplit(&out, s.a)
			}
		}
		s.orglen = len(out.b)
		if d.inPlace {
			d.done.Add(int64(s.orglen))
			d.at += s.n
			continue
		}
		s.raw = out.b
		if cap(out.b)-len(out.b) > len(out.b)/8 {
			s.raw = bytes.Clone(out.b)
		}
		if d.done.Add(int64(s.orglen)) > int64(len(d.out)) { // no need to go on: the sizes cannot add up
			corrupt()
		}
	}
}

// pngSplit cuts zlib data into IDAT chunks of the given size.
func pngSplit(o *buf, size int) {
	o.spread(0, size, 8, 4)
	for b := o.b; len(b) > 0; {
		l := min(len(b)-12, size)
		binary.BigEndian.PutUint32(b, uint32(l))
		copy(b[4:], "IDAT")
		binary.BigEndian.PutUint32(b[8+l:], crc32.ChecksumIEEE(b[4:8+l]))
		b = b[l+12:]
	}
}

// ---------- the plan: where the streams are and how to treat them ----------

type planModel struct {
	gap, size, chunk, row, bpp, line numModel
	kind, wbits                      [8]prob
	preset                           [64]prob
	hdr                              [2][256]prob
	p                                [16]prob
	batch                            prob
}

func newPlanModel() *planModel {
	m := &planModel{batch: prob{32768, 32768}}
	for _, x := range []*numModel{&m.gap, &m.size, &m.chunk, &m.row, &m.bpp, &m.line} {
		x.init()
	}
	for _, x := range [][]prob{m.kind[:], m.wbits[:], m.preset[:], m.hdr[0][:], m.hdr[1][:], m.p[:]} {
		probInit(x)
	}
	return m
}

// codePlan codes the list of streams. When decoding, st is empty, most limits
// the number of streams and s.org becomes the distance from the previous stream.
func codePlan(c *rc, st []stream, most int) []stream {
	m := newPlanModel()
	dec := c.mode == rcDec
	n := int64(c.num(&m.size, uint32(len(st))))
	if dec && n > int64(most) {
		corrupt()
	}
	num := func(m *numModel, v *int) { *v = sizeInt(uint64(c.num(m, uint32(*v)))) }
	tree := func(p []prob, nbits int, v *uint8) { *v = uint8(c.tree(p, nbits, int(*v))) }
	prev := 0
	for i := range int(n) {
		if dec { // grow step by step: a damaged count must not allocate gigabytes
			st = append(st, stream{})
		}
		s := &st[i]
		gap := s.org - prev
		num(&m.gap, &gap)
		if dec {
			s.org = gap // for now: distance from the previous stream
		}
		tree(m.kind[:], 3, &s.kind)
		if s.kind >= kCount {
			corrupt()
		}
		num(&m.size, &s.n)
		s.newbatch = c.prob(&m.batch, b2i(s.newbatch)) != 0
		if s.kind <= kPNG {
			tree(m.preset[:], 6, &s.preset)
			if int(s.preset) >= len(dfPresets) {
				corrupt()
			}
			if dec { // bare deflate streams always use the full window
				s.wbits = 15
			}
			if s.kind != kDeflate {
				bits := max(s.cmf>>4, 1)
				tree(m.wbits[:], 3, &bits)
				s.wbits = 8 + bits
				tree(m.hdr[0][:], 8, &s.cmf)
				tree(m.hdr[1][:], 8, &s.flg)
				num(&m.row, &s.row)
				if s.row != 0 {
					num(&m.bpp, &s.bpp)
				}
				if s.wbits < 9 || (s.row != 0 && (uint64(s.n)%(uint64(s.row)+1) != 0 || s.bpp == 0 || s.bpp > 8)) {
					corrupt()
				}
			}
			if s.kind == kPNG {
				if num(&m.chunk, &s.a); s.a == 0 {
					corrupt()
				}
			}
		} else {
			tree(m.p[:], 4, &s.p)
			switch s.kind {
			case kJPEG:
				num(&m.chunk, &s.a)
			case kBase64:
				if num(&m.line, &s.a); s.a > 128 {
					corrupt()
				}
			case kGIF:
				if s.p < 2 || s.p > 8 {
					corrupt()
				}
			}
		}
		prev = s.org + s.orglen
	}
	return st
}

// onLayerDropped is set by tests: a layer that cannot be undone exactly is a bug.
var onLayerDropped func()

// recompressForward returns false if there is nothing to do. maxScratch is
// raised to the most extra memory any stream needs to be rebuilt.
//
// fresh: where streams may start; receives the same for the next pass.
func recompressForward(threads int, b []byte, maxOut int, h *hints, fresh *[]span, maxScratch *uint64) (out, side buf, ok bool) {
	st := scanStreams(b, *fresh, maxOut)
	if len(st) == 0 {
		return out, side, false
	}
	sum := 0
	for i := range st {
		if sum >= batchWork {
			st[i].newbatch = true
			sum = 0
		}
		sum += st[i].work()
	}
	all := makeBatches(st)
	if err := parallel(threads, len(all), func(k int) {
		all[k].data = encodeBatch(b, st[all[k].i0:all[k].i1])
	}); err != nil {
		fail(err)
	}
	// drop the streams that did not work out
	kept, bat := st[:0], all[:0]
	for _, x := range all {
		before := len(kept)
		for _, s := range st[x.i0:x.i1] {
			if !s.ok {
				continue
			}
			s.newbatch = len(kept) > 0 && len(kept) == before
			if s.row != 0 {
				s.scratch = uint64(s.n) // for the filtered rows
			}
			*maxScratch = max(*maxScratch, s.scratch)
			kept = append(kept, s)
		}
		if len(kept) > before {
			bat = append(bat, x)
		}
	}
	if len(kept) == 0 {
		return out, side, false
	}

	ed := make([]edit, len(kept))
	size := len(b)
	for i, s := range kept {
		ed[i] = edit{s.org, s.orglen, s.n}
		size += s.n - s.orglen
	}
	h.remap(ed)
	out.b = make([]byte, 0, size)
	at := 0
	*fresh = make([]span, len(kept))
	for i := range kept {
		s := &kept[i]
		out.put(b[at:s.org])
		o := len(out.b)
		out.put(s.raw[:s.n])
		(*fresh)[i] = span{o, len(out.b)}
		at = s.org + s.orglen
		if s.row != 0 {
			h.pixels(o+s.n/(s.row+1), len(out.b), s.row, s.bpp)
		} else if s.hrow != 0 {
			h.pixels(o, len(out.b), s.hrow, s.hbpp)
		}
		s.raw = nil
	}
	out.put(b[at:])
	h.sort()

	c := newEncoder()
	codePlan(c, kept, 0)
	c.finish()
	side.varint(uint64(len(c.out)))
	side.varint(uint64(len(bat)))
	for _, x := range bat {
		side.varint(uint64(len(x.data)))
	}
	side.put(c.out)
	for _, x := range bat {
		side.put(x.data)
	}

	// The last line of defence: undo the whole layer and compare. Whatever goes
	// wrong in here, the caller's data must survive.
	same := false
	err := protect(func() {
		o := make([]byte, len(b))
		recompressInverse(threads, out.b, side.b, o, *maxScratch)
		same = bytes.Equal(o, b)
	})
	if err != nil || !same {
		if onLayerDropped != nil {
			onLayerDropped()
		}
		h.h = nil
		return buf{}, buf{}, false
	}
	return out, side, true
}

// recompressInverse fills out, which has the original size, from the output of
// the layer (t) and its side information. maxScratch limits the extra memory
// for rebuilding a stream.
func recompressInverse(threads int, t, side, out []byte, maxScratch uint64) {
	r := rd{b: side}
	pl, nb := r.varint(), r.varint()
	if nb > uint64(len(side)) || pl > uint64(len(side)) {
		corrupt()
	}
	size := make([]uint64, nb)
	for i := range size {
		size[i] = r.varint()
	}
	// every stream stands for at least one byte of the original
	st := codePlan(newDecoder(r.bytes(int(pl))), nil, len(out))
	p, jpegs := 0, 0
	for i := range st {
		s := &st[i]
		if s.org > len(t)-p || s.n > len(t)-p-s.org {
			corrupt()
		}
		s.off = p + s.org
		p = s.off + s.n
		if s.kind == kJPEG { // also bounds the time they can take
			if s.a > len(out)-jpegs || s.a < s.n { // the header (n bytes) is a part of the file (a bytes)
				corrupt()
			}
			jpegs += s.a
		}
	}
	bat := makeBatches(st)
	if uint64(len(bat)) != nb {
		corrupt()
	}
	for i := range bat {
		if size[i] > uint64(len(side)) {
			corrupt()
		}
		bat[i].data = r.bytes(int(size[i]))
	}
	if r.pos != len(side) {
		corrupt()
	}
	d := &decoder{t: t, out: out, s: st, maxScratch: maxScratch, inPlace: threads < 2 || len(bat) < 2}
	if err := parallel(threads, len(bat), func(k int) { d.batch(&bat[k]) }); err != nil {
		fail(err)
	}
	if !d.inPlace { // put the pieces together
		d.done.Store(0)
		for i := range st {
			s := &st[i]
			d.gap(s.off)
			done := int(d.done.Load())
			if s.orglen > len(out)-done {
				corrupt()
			}
			copy(out[done:], s.raw)
			d.done.Add(int64(s.orglen))
			d.at += s.n
			s.raw = nil
		}
	}
	d.gap(len(t))
	if d.done.Load() != int64(len(out)) {
		corrupt()
	}
}
