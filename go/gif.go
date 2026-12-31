package scheat

// GIF image data: LZW codes in sub-blocks. The region starts at the byte
// holding the minimum code size and ends with the block terminator.
// Counterpart of c/src/gif.c.

type gifParsed struct {
	px    []byte
	clear []uint32 // codes before each clear code
	bits  int
	used  int // also after a failure: bytes looked at
}

type gifModel struct {
	clear [2]prob
	hash  [16384]uint32
	used  []uint16 // places in hash that are taken
}

// reset empties the hash table. Files can ask for that after every code, so it
// must not cost more than what was put in.
func (m *gifModel) reset() {
	if len(m.used) > 1000 {
		clear(m.hash[:])
	} else {
		for _, h := range m.used {
			m.hash[h&16383] = 0
		}
	}
	m.used = m.used[:0]
}

func newGifModel() *gifModel {
	return &gifModel{clear: [2]prob{
		{1000, 1000},   // clear codes are rare ...
		{32768, 32768}, // ... unless the table is full
	}}
}

// gifParse decodes the image data at b. If it fails, only used is meaningful.
func gifParse(b []byte, maxPx int) (p gifParsed, ok bool) {
	n := len(b)
	if n < 4 || b[0] < 2 || b[0] > 8 {
		return p, false
	}
	// sub-blocks: all full except the last one
	i, total := 1, 0
	for {
		if i >= n {
			return p, false
		}
		l := int(b[i])
		if l == 0 {
			break
		}
		if i+1+l >= n || (l < 255 && b[i+1+l] != 0) {
			return p, false
		}
		total += l
		i += 1 + l
		p.used = i
	}
	if total < 16 {
		return p, false
	}
	p.used = i + 1
	p.bits = int(b[0])
	z := make([]byte, 0, total)
	for a := 1; b[a] != 0; a += 1 + int(b[a]) {
		z = append(z, b[a+1:a+1+int(b[a])]...)
	}

	var (
		prefix, length [4096]uint16
		suffix         [4096]uint8
	)
	clr := uint32(1) << b[0]
	eoi := clr + 1
	next, codes, size, prev := eoi+1, uint32(0), int(b[0])+1, -1
	r := bitReader{b: z}
	for k := range clr {
		length[k], suffix[k] = 1, uint8(k)
	}
	for {
		c := r.get(size)
		if r.bad {
			break
		}
		if c == clr {
			p.clear = append(p.clear, codes)
			next, size, prev = eoi+1, int(b[0])+1, -1
			continue
		}
		if c == eoi {
			ok = true
			break
		}
		if c > next || (c == next && (prev < 0 || next >= 4096)) || (prev < 0 && c >= clr) {
			break
		}
		codes++
		var l int
		x := c
		if c < next {
			l = int(length[c])
		} else { // the string that is just being defined
			l = int(length[prev]) + 1
			x = uint32(prev)
		}
		at := len(p.px)
		if at+l > maxPx {
			break
		}
		p.px = growBytes(p.px, l)
		s := p.px[at : at+l]
		o := l
		if c == next {
			o--
		}
		for o > 0 {
			o--
			s[o] = suffix[x]
			x = uint32(prefix[x])
		}
		if c == next {
			s[l-1] = s[0]
		}
		if prev >= 0 && next < 4096 {
			prefix[next] = uint16(prev)
			suffix[next] = s[0]
			length[next] = length[prev] + 1
			next++
		}
		if next == 1<<size && size < 12 {
			size++
		}
		prev = int(c)
	}
	if !ok || len(p.px) == 0 {
		return gifParsed{used: p.used + len(p.px)}, false
	}
	return p, true
}

// growBytes extends b by n bytes of undefined content.
func growBytes(b []byte, n int) []byte {
	if len(b)+n <= cap(b) {
		return b[:len(b)+n]
	}
	return append(b, make([]byte, n)...)
}

// gifCode replays a greedy LZW encoder for the pixels px; only the moments of
// the clear codes are coded. p is nil when decoding. The image data is appended
// to out, if given.
func gifCode(m *gifModel, c *rc, px []byte, codeBits int, p *gifParsed, out *buf) {
	var w bitWriter
	if out != nil {
		w.out = *out
		w.out.u8(byte(codeBits))
	}
	n, base := len(px), len(w.out.b)
	clr := uint32(1) << codeBits
	eoi := clr + 1
	next, seen, codes := eoi+1, eoi+1, uint32(0) // next: encoder's table, seen: decoder's
	i, ci, size, fresh := 0, 0, codeBits+1, true
	m.reset()
	for {
		// a clear code here? (always asked, usually answered as expected)
		for c.prob(&m.clear[b2i(next >= 4096 || codes == 0)], b2i(p != nil && ci < len(p.clear) && p.clear[ci] == codes)) != 0 {
			ci++
			w.put(clr, size)
			next, seen, size, fresh = eoi+1, eoi+1, codeBits+1, true
			m.reset()
			if len(w.out.b)-base > n*4+65536 {
				corrupt()
			}
		}
		if i >= n {
			break
		}
		code := uint32(px[i])
		i++
		for i < n { // longest known string
			key := code<<8 | uint32(px[i]) // entries are never 0: codes start above 5
			h := key * 0x9E3779B1 >> 18
			for m.hash[h] != 0 && m.hash[h]>>12 != key {
				h = (h + 1) & 16383
			}
			if m.hash[h] == 0 {
				if next < 4096 {
					m.hash[h] = key<<12 | next
					m.used = append(m.used, uint16(h))
				}
				next++
				break
			}
			code = m.hash[h] & 4095
			i++
		}
		w.put(code&(1<<size-1), size)
		codes++
		if !fresh && seen < 4096 {
			seen++
		}
		fresh = false
		if seen == 1<<size && size < 12 {
			size++
		}
	}
	w.put(eoi, size)
	w.align()
	if out == nil {
		return
	}
	w.out.spread(base, 255, 1, 0) // into sub-blocks: length, up to 255 bytes
	for a := base; a < len(w.out.b); a += 256 {
		w.out.b[a] = byte(min(len(w.out.b)-a, 256) - 1)
	}
	w.out.u8(0)
	*out = w.out
}
