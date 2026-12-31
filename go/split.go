package scheat

// x86 machine code. Calls, jumps and (in 64-bit code) data accesses contain an
// address relative to the instruction, so the same target looks different
// everywhere it is used. This layer makes these addresses absolute and moves
// them out of the code into three streams: calls, jumps, data. The code without
// them repeats far better, and so do the addresses among themselves.
// Counterpart of c/src/split.c.

import "encoding/binary"

const (
	codeBlock     = 4096    // code is recognised, and described, in blocks
	splitReach    = 1 << 27 // addresses further away than this are not touched
	splitContexts = 258 + 256
)

const (
	adrCalls = iota
	adrJumps
	adrData
	adrStreams
)

// opcodes that are often followed by a ModRM byte and an address. Bit 0:
// one-byte opcodes, bit 1: after 0x0f.
var opcodes = func() (op [256]uint8) {
	for _, x := range "\x03\x0b\x23\x2b\x33\x38\x39\x3a\x3b\x63" {
		op[x] |= 1
	}
	for _, x := range []byte{0x80, 0x81, 0x83, 0x85, 0x88, 0x89, 0x8a, 0x8b, 0x8d, 0xc6, 0xc7, 0xf6, 0xff} {
		op[x] |= 1
	}
	for _, x := range []byte{0x10, 0x11, 0x12, 0x16, 0x28, 0x29, 0x2e, 0x2f, 0x54, 0x57, 0x58, 0x59, 0x5c, 0x5e, 0x6e, 0x6f, 0x7f,
		0xaf, 0xb1, 0xb6, 0xb7, 0xbe, 0xbf, 0xc1, 0xef} {
		op[x] |= 2
	}
	return op
}()

// follows: may an address follow the byte x, which comes after q and p? Returns
// its stream (-1: no) and the context for the decision.
func follows(q, p, x byte, x64 bool) (stream, ctx int) {
	switch {
	case x == 0xe8:
		return adrCalls, int(p)
	case x == 0xe9:
		return adrJumps, 256
	case p == 0x0f && x&0xf0 == 0x80:
		return adrJumps, 257
	case x64 && x&0xc7 == 5 && (opcodes[p]&1 != 0 || q == 0x0f && opcodes[p]&2 != 0): // RIP-relative
		return adrData, 258 + int(p)
	}
	return -1, 0
}

// plausible: 0 and -4 are left to the linker.
func plausible(r uint32) bool { return r != 0 && r != 0xfffffffc && r+splitReach < 2*splitReach }

// ---------- recognising code ----------

const lookBlocks = 256 // blocks per job

type codeLook struct {
	good uint8
	code bool
	wide bool // much 64-bit code
}

func lookAt(b []byte, k int) codeLook {
	var at [4]int // short distances by position
	all, wide := 0, 0
	near := func(i int, top byte) {
		all++
		if top+1 < 2 { // top byte of a short distance, either way
			at[i&3]++
		}
	}
	for i, stop := k*codeBlock, min((k+1)*codeBlock, len(b)-7); i < stop; i++ {
		w := b[i : i+8 : i+8]
		x, y := w[0], w[1]
		if x&254 == 0xe8 {
			near(i, w[4])
		} else if x == 0x0f && y&0xf0 == 0x80 || x == 0xff && y == 0x15 {
			near(i, w[5])
		} else if x&0xf8 == 0x48 && (y == 0x8b || y == 0x8d || y == 0x89) {
			wide++
			if w[2]&0xc7 == 5 {
				near(i, w[6])
			}
		}
	}
	good := at[0] + at[1] + at[2] + at[3]
	// most of them at the same position modulo 4: numbers, or code of another processor
	uneven := max(at[0], at[1], at[2], at[3])*2 > good
	return codeLook{uint8(min(good, 255)), good >= 10 && good*3 >= all && !uneven, wide >= 24}
}

// findCode marks the blocks that contain code.
func findCode(threads int, b []byte, h *hints) []codeLook {
	blocks := (len(b) + codeBlock - 1) / codeBlock
	k := make([]codeLook, blocks)
	if err := parallel(threads, (blocks+lookBlocks-1)/lookBlocks, func(j int) {
		for i := j * lookBlocks; i < min((j+1)*lookBlocks, blocks); i++ {
			k[i] = lookAt(b, i)
		}
	}); err != nil {
		fail(err)
	}
	for i := range k {
		if k[i].code && h.at(i*codeBlock, min((i+1)*codeBlock, len(b))) != nil {
			k[i].code = false
		}
	}
	// the edges of code, and small gaps
	for i := 1; i < blocks; i++ {
		k[i].code = k[i].code || k[i-1].code && k[i].good >= 4
	}
	for i := blocks - 2; i >= 0; i-- {
		k[i].code = k[i].code || k[i+1].code && k[i].good >= 4
	}
	for i := 1; i+1 < blocks; i++ {
		k[i].code = k[i].code || k[i-1].code && (k[i+1].code || i+2 < blocks && k[i+2].code)
	}
	return k
}

// ---------- the layer ----------

// splitForward returns false if there is nothing to do. Side information: number
// of regions; for each the gap before it and its length * 2 + 64-bit, in blocks;
// the number of addresses in each stream; then, coded, whether an address was
// moved, wherever one may follow.
func splitForward(threads int, b []byte, out, side *buf, h *hints) bool {
	n := len(b)
	if n < codeBlock {
		return false
	}
	kind := findCode(threads, b, h)
	c := newEncoder()
	var flag [splitContexts]prob
	probInit(flag[:])
	var adr [adrStreams]buf
	var list buf
	var ed []edit
	t := make([]byte, 0, n+3)
	done := 0
	for k := 0; k < len(kind); {
		if !kind[k].code {
			k++
			continue
		}
		first, wide := k, 0
		for ; k < len(kind) && kind[k].code; k++ {
			wide += b2i(kind[k].wide)
		}
		x64 := wide*4 > k-first
		a, end := first*codeBlock, min(k*codeBlock, n)
		t = append(t, b[done:a]...)
		before := len(t)
		var q, p byte
		if a > 0 {
			q, p = b[a-2], b[a-1]
		}
		for i := a; i < end; {
			x := b[i]
			t = append(t, x)
			i++
			if end-i >= 4 {
				if s, ctx := follows(q, p, x, x64); s >= 0 {
					r := le32(b[i:])
					if c.prob(&flag[ctx], b2i(plausible(r))) != 0 {
						i += 4
						adr[s].b = binary.BigEndian.AppendUint32(adr[s].b, r+uint32(i))
						q, p = b[i-2], b[i-1]
						continue
					}
				}
			}
			q, p = p, x
		}
		list.varint(uint64(first - (done+codeBlock-1)/codeBlock))
		list.varint(uint64(k-first)<<1 | uint64(b2i(x64)))
		ed = append(ed, edit{a, end - a, len(t) - before})
		done = end
	}
	sum := 0
	for i := range adr {
		sum += len(adr[i].b) / 4
	}
	if sum < 64 {
		return false
	}
	t = append(t, b[done:]...)
	for len(t)%4 != 0 { // keep the addresses aligned
		t = append(t, 0)
	}
	side.varint(uint64(len(ed)))
	side.put(list.b)
	for i := range adr {
		side.varint(uint64(len(adr[i].b) / 4))
		t = append(t, adr[i].b...)
	}
	c.finish()
	side.put(c.out)
	out.b = t
	h.remap(ed)
	return true
}

// splitInverse fills out from the code and the addresses in t.
func splitInverse(t, side, out []byte) {
	org := len(out)
	r := rd{b: side}
	regions := r.varint()
	if regions > uint64(org/codeBlock)+1 {
		corrupt()
	}
	type region struct{ gap, v uint64 }
	list := make([]region, regions)
	for i := range list {
		list[i].gap = r.varint()
		list[i].v = r.varint()
	}
	var count [adrStreams]int
	sum := 0
	for i := range count {
		v := r.varint()
		if v > uint64(org/4-sum) {
			corrupt()
		}
		count[i] = int(v)
		sum += count[i]
	}
	rest := org - 4*sum // all but the addresses
	at := (rest + 3) &^ 3
	if len(t) != at+4*sum {
		corrupt()
	}
	var adr [adrStreams][]byte
	for i, k := range count {
		adr[i] = t[at : at+4*k]
		at += 4 * k
	}
	code := t[:rest]
	c := newDecoder(side[r.pos:])
	var flag [splitContexts]prob
	probInit(flag[:])
	o := 0
	plain := func(end int) { // copies up to the place end of the output
		if end-o > len(code) {
			corrupt()
		}
		copy(out[o:end], code)
		code = code[end-o:]
		o = end
	}
	limit := uint64(org / codeBlock)
	for _, x := range list {
		if x.gap > limit || x.v>>1 > limit+1 {
			corrupt()
		}
		a := ((o+codeBlock-1)/codeBlock + int(x.gap)) * codeBlock
		if a > org {
			corrupt()
		}
		plain(a)
		end, x64 := min(a+int(x.v>>1)*codeBlock, org), x.v&1 != 0
		var q, p byte
		if o > 0 {
			q, p = out[o-2], out[o-1]
		}
		for o < end {
			if len(code) == 0 {
				corrupt()
			}
			x := code[0]
			code = code[1:]
			out[o] = x
			o++
			if end-o >= 4 {
				if s, ctx := follows(q, p, x, x64); s >= 0 && c.prob(&flag[ctx], 0) != 0 {
					if len(adr[s]) == 0 {
						corrupt()
					}
					binary.LittleEndian.PutUint32(out[o:], be32(adr[s])-uint32(o+4))
					adr[s] = adr[s][4:]
					o += 4
					q, p = out[o-2], out[o-1]
					continue
				}
			}
			q, p = p, x
		}
	}
	plain(org)
	if len(code)+len(adr[0])+len(adr[1])+len(adr[2]) != 0 {
		corrupt()
	}
}
