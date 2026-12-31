package scheat

// Bit-level readers and writers for the formats Scheat takes apart: least
// significant bit first (deflate, GIF). Counterpart of c/src/bits.h.

import "encoding/binary"

type bitReader struct {
	b   []byte
	pos int // in bits
	bad bool
}

func (r *bitReader) peek(k int) uint32 { // k <= 16
	i := r.pos >> 3
	var v uint32
	if i+4 <= len(r.b) {
		v = binary.LittleEndian.Uint32(r.b[i:])
	} else {
		for j := 0; i+j < len(r.b); j++ {
			v |= uint32(r.b[i+j]) << (8 * j)
		}
	}
	return v >> (r.pos & 7) & (1<<(k&31) - 1)
}
func (r *bitReader) get(k int) uint32 {
	v := r.peek(k)
	r.pos += k
	if r.pos > len(r.b)*8 {
		r.bad = true
	}
	return v
}

type bitWriter struct {
	out buf
	acc uint64
	n   int // bits waiting in acc
}

func (w *bitWriter) put(v uint32, k int) { // k <= 32, v < 2^k
	w.acc |= uint64(v) << (w.n & 63)
	w.n += k
	for w.n >= 8 {
		w.out.u8(byte(w.acc))
		w.acc >>= 8
		w.n -= 8
	}
}
func (w *bitWriter) align() {
	if w.n != 0 {
		w.put(0, 8-w.n)
	}
}
