package scheat

// Finds uncompressed pictures and sound, so that the right predictor is used.
// Wrong guesses only cost compression, never correctness.
// Counterpart of c/src/media.c.

import (
	"bytes"
	"slices"
)

// hints about uncompressed media, sorted by position once sort was called.
type hints struct{ h []hint }

// Parameters of machine code among the general segments; only in hints and for
// context mixing.
const (
	parCode  = 65536       // and above
	parX86   = parCode     // + 1: 64-bit
	parARM64 = parCode | 4 // + position of the first instruction modulo 4
)

// edit is a change of the data: del bytes at `at` were replaced by ins bytes.
type edit struct{ at, del, ins int }

// span is the part of the data from a to before end.
type span struct{ a, end int }

func (h *hints) add(a, end, kind int, par uint32) {
	h.h = append(h.h, hint{a, end, par, uint8(kind)})
}
func (h *hints) pixels(a, end, row, bpp int) {
	if row < 32 || row > pixRowMax || end-a < 2*row {
		return
	}
	switch bpp {
	case 1:
		h.add(a, end, segPix8, pixPar(row, 1))
	case 3:
		h.add(a, end, segPix8, pixPar(row, 2))
	case 4:
		h.add(a, end, segPix8, pixPar(row, 3))
	default:
		h.add(a, end, segGen, pixPar(row, 0))
	}
}

// remap adjusts the hints to the edits, which are sorted by position.
func (h *hints) remap(ed []edit) {
	k, shift, out := 0, 0, h.h[:0]
	for _, x := range h.h {
		for k < len(ed) && ed[k].at+ed[k].del <= x.a {
			shift += ed[k].ins - ed[k].del
			k++
		}
		if k < len(ed) && ed[k].at < x.end {
			if x.par < parCode { // touched: forget it
				continue
			}
			if ed[k].at < x.a { // but code stays code
				x.a = ed[k].at + ed[k].ins
			}
			x.a += shift
			for ; k < len(ed) && ed[k].at+ed[k].del <= x.end; k++ {
				shift += ed[k].ins - ed[k].del
			}
			if k < len(ed) {
				x.end = min(x.end, ed[k].at)
			}
			x.end += shift
		} else {
			x.a += shift
			x.end += shift
		}
		out = append(out, x)
	}
	h.h = out
}

// sort orders the hints by position and drops overlaps.
func (h *hints) sort() {
	slices.SortStableFunc(h.h, func(x, y hint) int { return x.a - y.a })
	out := h.h[:0]
	for _, x := range h.h {
		if len(out) == 0 || x.a >= out[len(out)-1].end {
			out = append(out, x)
		}
	}
	h.h = out
}

// at returns the hint that covers most of [a, end), if there is one.
func (h *hints) at(a, end int) *hint {
	lo, hi := 0, len(h.h)
	for lo < hi {
		m := (lo + hi) / 2
		if h.h[m].end <= a {
			lo = m + 1
		} else {
			hi = m
		}
	}
	for ; lo < len(h.h) && h.h[lo].a < end; lo++ {
		x, y := max(h.h[lo].a, a), min(h.h[lo].end, end)
		if (y-x)*10 >= (end-a)*8 {
			return &h.h[lo]
		}
	}
	return nil
}

// The parsers below look at t, the data from the suspected start of a file to
// the end, and at, the position of t in the data. They return the number of
// bytes to skip. Offsets read from the data are int64: they may be anything up
// to 2^32.

func (h *hints) bmp(t []byte, at int) int {
	if len(t) < 54 || le32(t[6:]) != 0 {
		return 0
	}
	off, hs, w, ht := int64(le32(t[10:])), le32(t[14:]), int64(le32(t[18:])), le32(t[22:])
	planes, bits, cmp := le16(t[26:]), int64(le16(t[28:])), le32(t[30:])
	if ht>>31 != 0 { // top-down rows
		ht = -ht
	}
	if hs < 40 || hs > 124 || planes != 1 || (bits != 8 && bits != 24 && bits != 32) || (cmp != 0 && cmp != 3) {
		return 0
	}
	if w == 0 || w > 16384 || ht == 0 || ht > 65535 || off < int64(hs) {
		return 0
	}
	row := (w*bits + 31) / 32 * 4
	end := off + row*int64(ht)
	if end > int64(len(t)) {
		return 0
	}
	h.pixels(at+int(off), at+int(end), int(row), int(bits/8))
	return int(end)
}

func (h *hints) pnm(t []byte, at int) int { // P5: grey, P6: RGB
	bpp, p, n := 1, 2, len(t)
	if t[1] == '6' {
		bpp = 3
	}
	var v [3]int
	for k := 0; k < 3; k++ {
		for p < n && (t[p] == ' ' || t[p] == '\n' || t[p] == '\t' || t[p] == '\r') {
			p++
		}
		if p < n && t[p] == '#' {
			for p < n && t[p] != '\n' {
				if p++; p > 200 {
					return 0
				}
			}
			k--
			continue
		}
		start := p
		for ; p < n && t[p] >= '0' && t[p] <= '9' && v[k] < 100000; p++ {
			v[k] = v[k]*10 + int(t[p]) - '0'
		}
		if p == start || p > 200 {
			return 0
		}
	}
	p++
	if v[2] != 255 || v[0] == 0 || v[1] == 0 || p > n || int64(v[0])*int64(v[1])*int64(bpp) > int64(n-p) {
		return 0
	}
	size := v[0] * v[1] * bpp
	h.pixels(at+p, at+p+size, v[0]*bpp, bpp)
	return p + size
}

func (h *hints) wav(t []byte, at int) int {
	if len(t) < 44 || string(t[8:16]) != "WAVEfmt " {
		return 0
	}
	fl, tag, ch, bits := le32(t[16:]), le16(t[20:]), le16(t[22:]), le16(t[34:])
	if fl < 16 || fl > 64 || (tag != 1 && tag != 0xfffe) || ch < 1 || ch > 2 || (bits != 16 && bits != 24) {
		return 0
	}
	p := 20 + int(fl)
	for k := 0; k < 64 && p+8 <= len(t); k++ {
		l := int64(le32(t[p+4:]))
		if string(t[p:p+4]) == "data" {
			a := p + 8
			end := int(min(int64(a)+l, int64(len(t)))) // streams with an unknown length say 0xffffffff
			if end-a > 4096 {
				kind, par := segMono, uint32(0)
				if ch == 2 {
					kind = segStereo
				}
				if bits == 24 {
					par = sig24
				}
				h.add(at+a, at+end, kind, par)
			}
			return end
		}
		if l > int64(len(t)-p-8) {
			return 0
		}
		p += 8 + int(l) + int(l&1)
	}
	return 0
}

// tiff: work is the number of strips that may still be visited.
func (h *hints) tiff(t []byte, at int, work *int64) int {
	u16, u32, m := le16, func(b []byte) int64 { return int64(le32(b)) }, int64(len(t))
	be := t[0] == 'M'
	if be {
		u16, u32 = be16, func(b []byte) int64 { return int64(be32(b)) }
	}
	ifd := u32(t[4:])
	if ifd < 8 || ifd+2 > m {
		return 0
	}
	cnt := int64(u16(t[ifd:]))
	if cnt < 8 || cnt > 200 || ifd+2+12*cnt > m {
		return 0
	}
	var w, ht, ns, so, sc, scn int64
	bits, comp, spp, planar, is16 := int64(1), int64(1), int64(1), int64(1), false
	for k := range cnt {
		o := ifd + 2 + 12*k
		tag, typ, c := u16(t[o:]), u16(t[o+2:]), u32(t[o+4:])
		v, size, place := u32(t[o+8:]), int64(4), o+8
		if typ == 3 {
			v, size = int64(u16(t[o+8:])), 2
		}
		if size*c > 4 {
			place = u32(t[o+8:])
		}
		switch tag {
		case 256:
			w = v
		case 257:
			ht = v
		case 258:
			bits = int64(u16(t[o+8:]))
			if c > 2 {
				bits = 0
				if place+2 <= m {
					bits = int64(u16(t[place:]))
				}
			}
		case 259:
			comp = v
		case 273:
			if typ == 4 {
				so, ns = place, c
			}
		case 277:
			spp = v
		case 279:
			sc, scn, is16 = place, c&0x7fffffff, typ == 3 || c>>31 != 0
		case 284:
			planar = v
		}
	}
	if comp != 1 || planar != 1 || w == 0 || ht == 0 || w > 65535 || ht > 65535 || ns == 0 || scn != ns || (bits != 8 && bits != 16) {
		return 0
	}
	size := int64(4)
	if is16 {
		size = 2
	}
	if so+4*ns > m || sc+size*ns > m {
		return 0
	}
	if ns > *work {
		return 0
	}
	*work -= ns
	a := u32(t[so:]) // merge strips that follow each other
	end := a
	for k := range ns {
		o, l := u32(t[so+4*k:]), int64(0)
		if is16 {
			l = int64(u16(t[sc+2*k:]))
		} else {
			l = u32(t[sc+4*k:])
		}
		if o != end || l > m-min(o, m) {
			return 0
		}
		end += l
	}
	if row := w * spp * (bits / 8); bits == 8 {
		if row <= pixRowMax && end <= m {
			h.pixels(at+int(a), at+int(end), int(row), int(spp))
		}
	} else if spp == 1 && w >= 32 && w <= sigWMax && end-a > 4096 {
		par := uint32(w) | uint32(at+int(a))&1<<sigPhaseShift
		if be {
			par |= sigBE
		}
		h.add(at+int(a), at+int(end), segMono, par)
	}
	if a < 8 {
		return 0
	}
	return 4
}

// scan looks for BMP, PNM, TIFF and WAV files anywhere in b.
func (h *hints) scan(b []byte) {
	work := int64(len(b)/4 + 65536)
	for i := 0; i+64 < len(b); {
		l, t := 0, b[i:]
		switch b[i] {
		case 'B':
			if t[1] == 'M' {
				l = h.bmp(t, i)
			}
		case 'R':
			if string(t[:4]) == "RIFF" {
				l = h.wav(t, i)
			}
		case 'P':
			if (t[1] == '5' || t[1] == '6') && (t[2] == '\n' || t[2] == ' ') {
				l = h.pnm(t, i)
			}
		case 'I', 'M':
			if bytes.HasPrefix(t, []byte("II*\x00")) || bytes.HasPrefix(t, []byte("MM\x00*")) {
				l = h.tiff(t, i, &work)
			}
		}
		i += max(l, 1)
	}
}
