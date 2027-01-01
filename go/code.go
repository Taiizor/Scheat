package scheat

// Machine code: where an address follows in x86 code, and the contexts that
// predict x86 and ARM64 code for the mixing model.
// Counterpart of c/src/code.h and of a part of mix_code.inc.

// addressOpcodes are often followed by a ModRM byte and an address. Bit 0:
// one-byte opcodes, bit 1: after 0x0f.
var addressOpcodes = func() (op [256]uint8) {
	for _, x := range []byte{0x03, 0x0b, 0x23, 0x2b, 0x33, 0x38, 0x39, 0x3a, 0x3b, 0x63, 0x80, 0x81, 0x83, 0x85, 0x88, 0x89, 0x8a, 0x8b, 0x8d,
		0xc6, 0xc7, 0xf6, 0xff} {
		op[x] |= 1
	}
	for _, x := range []byte{0x10, 0x11, 0x12, 0x16, 0x28, 0x29, 0x2e, 0x2f, 0x54, 0x57, 0x58, 0x59, 0x5c, 0x5e, 0x6e, 0x6f, 0x7f,
		0xaf, 0xb1, 0xb6, 0xb7, 0xbe, 0xbf, 0xc1, 0xef} {
		op[x] |= 2
	}
	return op
}()

// hasAddress: is the ModRM byte x, which comes after q and p, followed by an
// address (in 64-bit code)?
func hasAddress(q, p, x byte) bool {
	return x&0xc7 == 5 && (addressOpcodes[p]&1 != 0 || q == 0x0f && addressOpcodes[p]&2 != 0)
}

// ---------- a light x86 parser ----------
//
// It does not know all instructions; after a mistake it is soon back on track.

const (
	xOpcode = iota
	xMap1
	xMap23
	xVex
	xModRM
	xSib
	xOffset
	xNumber

	x86ModRM   = 128 // a ModRM byte follows
	x86Operand = 5   // 4 bytes, or 2 after the prefix 0x66
)

// x86One and x86Two: what follows an opcode, and one after 0x0f. x86ModRM, and
// the number of bytes at the end.
var x86One, x86Two = func() (one, two [256]uint8) {
	for i := range 256 {
		v, low := 0, i&7
		switch {
		case i < 0x40 && low < 4, i == 0x62, i == 0x63, i >= 0x84 && i < 0x90, i >= 0xd0 && i < 0xd4, i >= 0xd8 && i < 0xe0, i == 0xf6, i == 0xf7, i >= 0xfe:
			v = x86ModRM
		case i == 0x6b, i == 0x80, i == 0x82, i == 0x83, i == 0xc0, i == 0xc1, i == 0xc6:
			v = x86ModRM | 1
		case i == 0x69, i == 0x81, i == 0xc7:
			v = x86ModRM | x86Operand
		case i < 0x40 && low == 5, i == 0x68, i == 0xa9, i >= 0xb8 && i < 0xc0:
			v = x86Operand
		case i < 0x40 && low == 4, i == 0x6a, i >= 0x70 && i < 0x80, i == 0xa8, i >= 0xb0 && i < 0xb8, i == 0xcd, i >= 0xe0 && i < 0xe8, i == 0xeb:
			v = 1
		case i >= 0xa0 && i < 0xa4:
			v = 4
		case i == 0xc2:
			v = 2
		case i == 0xc8:
			v = 3
		}
		one[i], two[i] = uint8(v), x86ModRM
		if i >= 0x80 && i < 0x90 || i >= 0xc8 && i < 0xd0 {
			two[i] = 0
		}
	}
	for _, x := range []byte{0x05, 0x06, 0x07, 0x08, 0x09, 0x0b, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x77, 0xa0, 0xa1, 0xa2, 0xa8, 0xa9, 0xaa} {
		two[x] = 0
	}
	for _, x := range []byte{0x70, 0x71, 0x72, 0x73, 0xa4, 0xac, 0xba, 0xc2, 0xc4, 0xc5, 0xc6} {
		two[x] |= 1
	}
	return one, two
}()

type x86Parser struct {
	insn   [5]uint32 // this and the last four instructions: map << 24 | opcode << 16 | ModRM << 8 | prefixes
	hash   uint32    // of the bytes of this instruction so far
	state  uint32
	left   uint32 // bytes left of this part
	number uint32 // bytes of the number at the end
}

// rest: ModRM, SIB and offset are complete.
func (x *x86Parser) rest() {
	x.left, x.state = x.number, xNumber
	if x.left == 0 {
		copy(x.insn[1:], x.insn[:4])
		x.insn[0], x.hash, x.state = 0, 0, xOpcode
	}
}
func (x *x86Parser) offset() {
	if x.left != 0 {
		x.state = xOffset
	} else {
		x.rest()
	}
}
func (x *x86Parser) opcode(b uint32, follows uint8) {
	x.insn[0] |= b << 16
	x.number = uint32(follows & 7)
	if x.number == x86Operand {
		x.number = 4 >> (x.insn[0] & 1)
	}
	if follows&x86ModRM != 0 {
		x.state = xModRM
	} else {
		x.rest()
	}
}

// next takes the next byte b, which comes after q and p.
func (x *x86Parser) next(q, p, b uint32, x64 bool) {
	x.hash = (x.hash + b + 1) * 0x2F0B4C47
	insn := x.insn[0]
	switch x.state {
	case xOpcode:
		switch {
		case b == 0x66:
			x.insn[0] |= 1
		case b == 0xf2:
			x.insn[0] |= 2
		case b == 0xf3:
			x.insn[0] |= 4
		case b == 0xf0 || b == 0x2e || b == 0x3e || b == 0x26 || b == 0x36 || b == 0x64 || b == 0x65:
		case x64 && b&0xf0 == 0x40: // REX
			x.insn[0] = insn&7 | (b&15)<<3 | 128
		case b == 0x0f:
			x.state = xMap1
		case x64 && (b == 0xc4 || b == 0xc5):
			x.state, x.left = xVex, 0xc6-b
		default:
			x.opcode(b, x86One[b&255])
			if x64 && b >= 0xb8 && b < 0xc0 && insn&64 != 0 {
				x.left = 8 // the only long number
			}
		}
	case xVex:
		if x.left--; x.left == 0 {
			x.insn[0] |= 4 << 24
			x.state = xMap1
		}
	case xMap1:
		switch {
		case insn>>24 != 0:
			x.opcode(b, x86Two[b&255]|x86ModRM)
		case b == 0x38 || b == 0x3a:
			x.insn[0] |= (2 + (b>>1)&1) << 24
			x.state = xMap23
		default:
			x.insn[0] |= 1 << 24
			x.opcode(b, x86Two[b&255])
		}
	case xMap23:
		x.opcode(b, x86ModRM|uint8(b2i(insn>>24 == 3)))
	case xModRM:
		mod, rm := b>>6, b&7
		x.insn[0] |= b << 8
		if insn>>17 == 0xf6>>1 && b>>4&3 == 0 { // TEST
			x.number = 1
			if insn>>16&1 != 0 {
				x.number = 4 >> (insn & 1)
			}
		}
		x.left = 0
		switch {
		case mod == 1:
			x.left = 1
		case mod == 2, mod == 0 && rm == 5 && !(x64 && hasAddress(byte(q), byte(p), byte(b))): // else it was removed
			x.left = 4
		}
		if mod != 3 && rm == 4 {
			x.state = xSib
		} else {
			x.offset()
		}
	case xSib:
		if insn&0xc000 == 0 && b&7 == 5 {
			x.left = 4
		}
		x.offset()
	case xOffset:
		x.left--
		x.offset()
	case xNumber:
		if x.left--; x.left == 0 {
			x.number = 0
			x.rest()
		}
	}
}

// ---------- contexts ----------

const (
	hashA = 0x2F0B4C47
	hashB = 0x3D4D51CB
	hashC = 0x2C9277B5
	hashD = 0x6F4F2A35
	hashE = 0x85EBCA6B
	hashF = 0x9E3779B1
)

func codeCtx(key, x, i uint32) uint32 { return (key^(x+i*0x1000193)*hashE)*hashD + i }

// contexts returns the selector of the network.
func (x *x86Parser) contexts(h *[16]uint32, full int, c8 uint64) uint32 {
	c4, in := uint32(c8), &x.insn
	c1, part := c4&255, x.state
	if x.state >= xOffset {
		part |= x.left << 3
	}
	k := (x.hash+1)*hashF + part*hashA
	kop := (in[0]>>8+1)*hashE + part*hashB
	x33 := codeCtx(k, (in[1]>>16*hashB^in[2]>>16)*hashC^in[3]>>16^(in[4]>>16)*hashD, 34)
	x27, x17 := codeCtx(part, c1, 28), (c4&0xffff00)*hashA+1
	x1, x22 := codeCtx(k, in[1]>>16, 2), codeCtx(kop, in[1], 23)
	if full != 0 {
		h[0] = c4>>16*hashC + 4
		h[1] = x33
		h[2] = codeCtx(part, c4&0xffff, 26)
		h[3] = x27
		h[4] = codeCtx(k, in[2], 8)
		h[5], h[6] = x1, x22
		h[7] = codeCtx(k, in[1]*hashB^in[2], 5)
		h[8], h[9] = x17, k
		if full == 2 {
			h[10] = codeCtx(kop, c4&0xffff, 33)
			h[11], h[12] = order(c8, 2), order(c8, 8)
			h[13] = codeCtx(k, in[1]&0xff00, 29)
		}
	} else {
		h[0], h[1], h[2], h[3], h[4], h[5] = x33, x27, x17, x1, k, x22
	}
	return x.state<<5 | c1>>3
}

// armState: the last four instructions, and for every opcode the last two.
type armState struct {
	w    [4]uint32
	same [256][2]uint32
}

// next: the last four bytes were an instruction.
func (a *armState) next(c4 uint32) {
	copy(a.w[1:], a.w[:3])
	a.w[0] = c4
	same := &a.same[c4>>24]
	same[1], same[0] = same[0], c4
}

// contexts: j is the position in the instruction; opcodes come first. Returns
// the selectors of the network and of the first probability map.
func (a *armState) contexts(h *[16]uint32, full int, c4, j uint32) (uint32, uint32) {
	now := c4 & (1<<(8*j) - 1) // this instruction so far
	w1, w2, sh := a.w[0], a.w[1], 24-8*j
	op1 := w1 >> 24
	op, near := uint32(256), op1
	var same, same2 uint32
	if j > 0 {
		op = now >> (8 * (j - 1))
		near = op
		same, same2 = a.same[op&255][0], a.same[op&255][1]
	}
	k := (now+1)*hashF + j*hashA
	kop := (op+1)*hashE + j*hashA
	x8 := codeCtx(k, op1<<8|w1&31, 9)
	x17 := codeCtx(k, op1<<24|w2>>24<<16|a.w[2]>>24<<8|a.w[3]>>24, 18)
	x19, x22 := codeCtx(kop, w1, 20), codeCtx(kop, same>>sh&255, 23)
	x24 := codeCtx(kop, (w1>>sh&255)<<8|w2>>sh&255, 25)
	if full != 0 {
		h[0] = codeCtx(0, c4&255|j<<8, 35)
		h[1] = codeCtx(k, w1>>21<<11|w2>>21, 13)
		h[2], h[3], h[4], h[5] = x24, x8, x19, x17
		h[6] = codeCtx(k, same2*hashB^same, 38)
		h[7] = k
		h[8] = codeCtx(kop, (w1&31)<<5|w2&31, 21)
		h[9] = x22
		if full == 2 {
			h[10] = codeCtx(kop, w1&0x3ff|op1<<16, 22)
			h[11] = codeCtx(kop, (same>>sh&255)<<8|same2>>sh&255, 24)
			h[12] = codeCtx(k, w2, 10)
			h[13] = codeCtx(k, w1&0xffe0001f, 12)
		}
	} else {
		h[0], h[1], h[2], h[3], h[4], h[5] = x22, x19, x8, x17, k, x24
	}
	return j<<6 | near>>2, near
}
