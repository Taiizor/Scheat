package scheat

// ARM64 machine code. Like split.go, this layer makes addresses absolute and
// moves them into streams of their own: calls (BL), distant jumps (B), data
// (ADRP). An ADRP holds only the 4 KB page; the rest of the address is in one of
// the next instructions and is moved along. The instructions stay where they
// are, with the opcode as the first byte instead of the last.
// Counterpart of c/src/arm64.c.

import "encoding/binary"

const (
	armWindow   = 8    // so many instructions after ADRP may hold the rest
	armNearJump = 256  // shorter jumps (in instructions) are left alone
	armPage     = 4096 // bytes
	armPerPage  = armPage / 4

	// what is left of an instruction whose address was moved
	armCall       = 0x94000000
	armJump       = 0x14000000
	armAdrpKept   = 0x9f00001f
	armOffsetBits = 4095 << 10
)

func isAdrp(w uint32) bool { return w&0x9f000000 == 0x90000000 }
func imm26(w uint32) int32 { return int32(w<<6) >> 6 }
func imm21(w uint32) int32 { return int32(((w>>5&0x7ffff)<<2|w>>29&3)<<11) >> 11 }

// offsetShift: ADD, load or store with a 12-bit offset: how far must the offset
// be shifted? -1: something else.
func offsetShift(w uint32) int {
	if w&0xffc00000 == 0x91000000 {
		return 0
	}
	s := int(w >> 30)
	if w&0x04800000 == 0x04800000 {
		s += 4
	}
	if w&0x3b000000 != 0x39000000 || s > 4 {
		return -1
	}
	return s
}

// ---------- recognising code ----------

type armBlock struct {
	score int // percent of usual opcodes
	signs int // what hardly occurs in other data
	phase int // where instructions start, modulo 4
	code  bool
}

var armUsual = func() (t [256]uint8) {
	for _, x := range []byte{0x14, 0x17, 0x1e, 0x2a, 0x39, 0x3d, 0x4e, 0x52, 0x54, 0x6b, 0x6e, 0x71, 0x8b, 0x90, 0x91, 0x94,
		0x97, 0xa9, 0xaa, 0xad, 0xb0, 0xb4, 0xb9, 0xd0, 0xd1, 0xd2, 0xd6, 0xeb, 0xf0, 0xf1, 0xf8, 0xf9} {
		t[x] = 1
	}
	return t
}()

func armLook(b []byte, k int) (x armBlock) {
	a, end := k*codeBlock, min((k+1)*codeBlock, len(b))
	var c [4]int
	for i := a; i < end; i++ {
		c[(i+1)&3] += int(armUsual[b[i]])
	}
	for i := 1; i < 4; i++ {
		if c[i] > c[x.phase] {
			x.phase = i
		}
	}
	for i := a + x.phase; i < end && i+4 <= len(b); i += 4 {
		w := le32(b[i:])
		if w == 0xd65f03c0 || w&0xfe007fff == 0xa8007bfd { // RET; STP or LDP of x29 and x30 on the stack
			x.signs++
		}
		if isAdrp(w) && i+8 <= len(b) {
			if y := le32(b[i+4:]); y>>5&31 == w&31 && offsetShift(y) >= 0 {
				x.signs++
			}
		}
	}
	x.score = c[x.phase] * 400 / (end - a)
	return x
}
func findARM64(threads int, b []byte, h *hints) []armBlock {
	blocks := (len(b) + codeBlock - 1) / codeBlock
	k := make([]armBlock, blocks)
	if err := parallel(threads, (blocks+lookBlocks-1)/lookBlocks, func(j int) {
		for i := j * lookBlocks; i < min((j+1)*lookBlocks, blocks); i++ {
			k[i] = armLook(b, i)
		}
	}); err != nil {
		fail(err)
	}
	for i := range k {
		k[i].code = k[i].score >= 45 && k[i].signs >= 4 && h.at(i*codeBlock, min((i+1)*codeBlock, len(b))) == nil
	}
	// the edges of code, and small gaps
	joins := func(x, y *armBlock) bool { return x.score >= 30 && y.code && x.phase == y.phase }
	for i := 1; i < blocks; i++ {
		k[i].code = k[i].code || joins(&k[i], &k[i-1])
	}
	for i := blocks - 2; i >= 0; i-- {
		k[i].code = k[i].code || joins(&k[i], &k[i+1])
	}
	for i := 1; i+1 < blocks; i++ {
		p := k[i-1]
		if k[i].code || !p.code {
			continue
		}
		if k[i+1].code && k[i+1].phase == p.phase || i+2 < blocks && k[i+2].code && k[i+2].phase == p.phase {
			k[i].code, k[i].phase = true, p.phase
		}
	}
	return k
}

// pageOffset: where do pages begin? Two uses of the same address in different
// pages differ by one in ADRP. Returns the position of the instruction at the
// start of b in its page, in instructions.
func pageOffset(b []byte) int {
	const n = armPerPage
	var vote [n + 1]int
	var last [4096]struct {
		at   int // + 1
		page int32
	}
	for i := 0; i+8 <= len(b); i += 4 {
		w, x := le32(b[i:]), le32(b[i+4:])
		s := offsetShift(x)
		if !isAdrp(w) || s < 0 || x>>5&31 != w&31 {
			continue
		}
		l, at, page := &last[(x>>10&4095)<<s&4095], i/4+1, imm21(w)
		if l.at != 0 {
			d := at - l.at
			less, q := int(l.page-page), d/n
			if d%n != 0 && q < 16 && (less == q || less == q+1) { // a boundary in (u, v], or none there
				u, v, y := (l.at-1)%n, (at-1)%n, 1
				if less == q {
					y = -1
				}
				vote[u+1] += y
				vote[v+1] -= y
				if u > v {
					vote[0] += y
				}
			}
		}
		l.at, l.page = at, page
	}
	sum, most, best := 0, 0, 0
	for i := range n {
		if sum += vote[i]; sum > most {
			most, best = sum, i
		}
	}
	return (n - best) % n
}

// ---------- the layer ----------

// armWait is the rest of an address, and how long to look for its place.
type armWait struct {
	rest  uint32
	until int
}

// arm64Forward returns false if there is nothing to do. Side information: number
// of regions; for each the gap before it in blocks, its length in blocks * 4 +
// phase, pageOffset; the number of addresses in each stream; then, coded,
// whether an address was moved, wherever an instruction looks like it.
func arm64Forward(threads int, b []byte, out, side *buf, h *hints) bool {
	n := len(b)
	if n < codeBlock {
		return false
	}
	kind := findARM64(threads, b, h)
	c := newEncoder()
	var flag [adrStreams]prob
	probInit(flag[:])
	var adr [adrStreams]buf
	var list buf
	var found []hint
	var t []byte
	done := 0
	for k := 0; k < len(kind); {
		if !kind[k].code {
			k++
			continue
		}
		if t == nil {
			t = append(make([]byte, 0, n+n/16), b...)
		}
		first, phase := k, kind[k].phase
		for k < len(kind) && kind[k].code && kind[k].phase == phase {
			k++
		}
		end := min(k*codeBlock, n)
		a := min(first*codeBlock+phase, end)
		page := pageOffset(b[a:end])
		var wait [32]armWait
		move := func(s int, v uint32) {
			c.prob(&flag[s], 1)
			adr[s].b = binary.BigEndian.AppendUint32(adr[s].b, v)
		}
		for i := a; i+4 <= end; i += 4 {
			w := le32(b[i:])
			pc := uint32((i-a)/4 + page + first*armPerPage)
			switch {
			case w == armCall:
				c.prob(&flag[adrCalls], 0)
			case w == armJump:
				c.prob(&flag[adrJumps], 0)
			case w>>26 == armCall>>26:
				move(adrCalls, pc+uint32(imm26(w)))
				w = armCall
			case w>>26 == armJump>>26:
				if d := uint32(imm26(w)); d+armNearJump > 2*armNearJump {
					move(adrJumps, pc+d)
					w = armJump
				}
			case isAdrp(w):
				r, to := w&31, pc/armPerPage+uint32(imm21(w))
				wait[r].until = 0
				if w&^armAdrpKept == 0 {
					c.prob(&flag[adrData], 0)
				} else if to < 1<<20 { // within the 4 GB that the stream can express
					rest := uint32(0)
					for j := i + 4; j <= i+4*armWindow && j+4 <= end; j += 4 {
						x := le32(b[j:])
						if isAdrp(x) && x&31 == r {
							break
						}
						s := offsetShift(x)
						if s < 0 || x>>5&31 != r {
							continue
						}
						if o := (x >> 10 & 4095) << s; o < armPage {
							rest, wait[r].until = o, j
						}
						break
					}
					move(adrData, to*armPage|rest)
					w &= armAdrpKept
				}
			case i > 0 && wait[w>>5&31].until == i:
				w &^= armOffsetBits
			}
			binary.BigEndian.PutUint32(t[i:], w)
		}
		list.varint(uint64(first - (done+codeBlock-1)/codeBlock))
		list.varint(uint64(k-first)<<2 | uint64(phase))
		list.varint(uint64(page))
		found = append(found, hint{a: first*codeBlock + phase, end: end, kind: segGen, par: parARM64 | uint32(phase)})
		done = end
	}
	sum := 0
	for i := range adr {
		sum += len(adr[i].b) / 4
	}
	if sum < 64 {
		return false
	}
	for len(t)%4 != 0 { // keep the addresses aligned
		t = append(t, 0)
	}
	side.varint(uint64(len(found)))
	side.put(list.b)
	for i := range adr {
		side.varint(uint64(len(adr[i].b) / 4))
		t = append(t, adr[i].b...)
	}
	c.finish()
	side.put(c.out)
	out.b = t
	h.h = append(h.h, found...)
	h.sort()
	return true
}

// arm64Inverse fills out from the code and the addresses in t.
func arm64Inverse(t, side, out []byte) {
	org := len(out)
	limit := uint64(org / codeBlock)
	r := rd{b: side}
	regions := r.varint()
	if regions > limit+1 {
		corrupt()
	}
	type region struct{ gap, v, page uint64 }
	list := make([]region, regions)
	for i := range list {
		list[i].gap = r.varint()
		list[i].v = r.varint()
		list[i].page = r.varint()
	}
	pad := (org + 3) &^ 3
	if len(t) < pad || (len(t)-pad)%4 != 0 {
		corrupt()
	}
	tail := t[pad:]
	var adr [adrStreams][]byte
	for i := range adr {
		k := r.varint()
		if k > uint64(len(tail)/4) {
			corrupt()
		}
		adr[i], tail = tail[:4*k], tail[4*k:]
	}
	if len(tail) != 0 {
		corrupt()
	}
	next := func(s int) uint32 {
		if len(adr[s]) == 0 {
			corrupt()
		}
		v := be32(adr[s])
		adr[s] = adr[s][4:]
		return v
	}
	c := newDecoder(side[r.pos:])
	var flag [adrStreams]prob
	probInit(flag[:])
	copy(out, t)
	done := 0
	for _, x := range list {
		first := uint64((done + codeBlock - 1) / codeBlock)
		if x.gap > limit || x.v>>2 > limit+1 || (first+x.gap)*codeBlock > uint64(org) || x.page >= armPerPage {
			corrupt()
		}
		start := int(first + x.gap)
		a, end := start*codeBlock+int(x.v&3), min((start+int(x.v>>2))*codeBlock, org)
		var wait [32]armWait
		for i := a; i+4 <= end; i += 4 {
			w := be32(t[i:])
			pc := uint32((i-a)/4 + int(x.page) + start*armPerPage)
			if w == armCall || w == armJump {
				s := adrCalls
				if w == armJump {
					s = adrJumps
				}
				if c.prob(&flag[s], 0) != 0 {
					w |= (next(s) - pc) & 0x3ffffff
				}
			} else if isAdrp(w) {
				wait[w&31].until = 0
				if w&^armAdrpKept == 0 && c.prob(&flag[adrData], 0) != 0 {
					v := next(adrData)
					d := v/armPage - pc/armPerPage
					wait[w&31] = armWait{v % armPage, i + 4*armWindow}
					w |= (d&3)<<29 | (d>>2&0x7ffff)<<5
				}
			} else if l := &wait[w>>5&31]; l.until != 0 && l.until >= i {
				if s := offsetShift(w); s >= 0 {
					if w&armOffsetBits == 0 {
						w |= l.rest >> s << 10
					}
					l.until = 0
				}
			}
			binary.LittleEndian.PutUint32(out[i:], w)
		}
		done = end
	}
	if len(adr[0])+len(adr[1])+len(adr[2]) != 0 {
		corrupt()
	}
}
