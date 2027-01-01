package scheat

// Errors, buffers, checksums, numeric tables and the arithmetic coder.
// Counterpart of c/src/common.c and common.h.

import (
	"encoding/binary"
	"math"
	"math/bits"
	"runtime"
	"sync"
)

// ---------- error handling ----------
//
// The C code leaves a failing job with longjmp. Here a job panics with a
// failure, and protect, which every job runs under, turns it into an error.

type failure struct{ err error }

func fail(err error) { panic(failure{err}) }
func corrupt()       { panic(failure{ErrCorrupt}) }

// internalError wraps a run-time error (an index out of range, say). Damaged
// input is supposed to be refused by explicit checks; this is the safety net.
type internalError struct{ err runtime.Error }

func (e *internalError) Error() string { return "scheat: internal error: " + e.err.Error() }
func (e *internalError) Unwrap() error { return e.err }

// onInternalError is set by tests, which want to know when the net was needed.
var onInternalError func(err runtime.Error)

func protect(fn func()) (err error) {
	defer func() {
		switch r := recover().(type) {
		case nil:
		case failure:
			err = r.err
		case runtime.Error:
			if onInternalError != nil {
				onInternalError(r)
			}
			err = &internalError{r}
		default:
			panic(r)
		}
	}()
	fn()
	return nil
}

// sizeInt converts a size to int. Sizes that do not fit (on 32-bit systems) are refused.
func sizeInt(n uint64) int {
	if n > math.MaxInt-256 {
		fail(ErrLimit)
	}
	return int(n)
}

// ---------- buffers ----------

// buf is a growing byte buffer. If max is not 0, growing beyond max bytes means damaged data.
type buf struct {
	b   []byte
	max int
}

// need makes room for extra more bytes.
func (b *buf) need(extra int) {
	n := len(b.b)
	if cap(b.b)-n >= extra {
		return
	}
	if b.max != 0 && extra > b.max-n {
		corrupt()
	}
	c := max(cap(b.b)*2, n+extra, 256)
	if b.max != 0 {
		c = min(c, b.max)
	}
	b.b = append(make([]byte, 0, c), b.b...)
}

// spread cuts b[from:] into pieces and makes gaps of undefined content before and after each of them.
func (b *buf) spread(from, piece, before, after int) {
	n, add := len(b.b)-from, before+after
	k := n/piece + b2i(n%piece != 0)
	if uint64(k)*uint64(add) > uint64(math.MaxInt-len(b.b)) {
		corrupt()
	}
	b.need(k * add)
	end := len(b.b)
	b.b = b.b[:end+k*add]
	for i := k - 1; i >= 0; i-- {
		at := from + i*piece
		copy(b.b[at+i*add+before:], b.b[at:min(at+piece, end)])
	}
}

func (b *buf) u8(v byte) {
	if len(b.b) == cap(b.b) {
		b.need(1)
	}
	b.b = append(b.b, v)
}
func (b *buf) put(p []byte) {
	b.need(len(p))
	b.b = append(b.b, p...)
}
func (b *buf) varint(v uint64) { b.b = binary.AppendUvarint(b.b, v) }
func (b *buf) le64(v uint64)   { b.b = binary.LittleEndian.AppendUint64(b.b, v) }

// rd is a bounded reader; reading beyond the end means damaged data.
type rd struct {
	b   []byte
	pos int
}

func (r *rd) bytes(n int) []byte {
	if n < 0 || n > len(r.b)-r.pos {
		corrupt()
	}
	p := r.b[r.pos : r.pos+n : r.pos+n]
	r.pos += n
	return p
}
func (r *rd) u8() byte { return r.bytes(1)[0] }
func (r *rd) varint() uint64 {
	var v uint64
	for s := 0; s < 64; s += 7 {
		b := r.u8()
		if s == 63 && b > 1 {
			break
		}
		v |= uint64(b&127) << s
		if b < 128 {
			return v
		}
	}
	corrupt()
	return 0
}

func le16(b []byte) uint32 { return uint32(binary.LittleEndian.Uint16(b)) }
func be16(b []byte) uint32 { return uint32(binary.BigEndian.Uint16(b)) }
func le32(b []byte) uint32 { return binary.LittleEndian.Uint32(b) }
func be32(b []byte) uint32 { return binary.BigEndian.Uint32(b) }

func ilog2(v uint32) int { return bits.Len32(v) - 1 } // v >= 1

func b2i(b bool) int {
	if b {
		return 1
	}
	return 0
}

func abs32(v int32) int32 {
	if v < 0 {
		return -v
	}
	return v
}

// last8 returns the up to eight bytes before pos, most recent in the low byte.
func last8(s []byte, pos int) uint64 {
	if pos >= 8 {
		return binary.BigEndian.Uint64(s[pos-8:])
	}
	var v uint64
	for k := 1; k <= pos; k++ {
		v |= uint64(s[pos-k]) << (8 * (k - 1))
	}
	return v
}

// ---------- checksums ----------

func adler32(b []byte) uint32 {
	a, s := uint32(1), uint32(0)
	for len(b) > 0 {
		n := min(5552, len(b))
		for _, x := range b[:n] {
			a += uint32(x)
			s += a
		}
		b = b[n:]
		a %= 65521
		s %= 65521
	}
	return s<<16 | a
}

const (
	xxP1 uint64 = 0x9E3779B185EBCA87
	xxP2 uint64 = 0xC2B2AE3D27D4EB4F
	xxP3 uint64 = 0x165667B19E3779F9
	xxP4 uint64 = 0x85EBCA77C2B2AE63
	xxP5 uint64 = 0x27D4EB2F165667C5
)

func xxRound(a, v uint64) uint64 { return bits.RotateLeft64(a+v*xxP2, 31) * xxP1 }

// xxh64 is XXH64 with seed 0.
func xxh64(b []byte) uint64 {
	n := uint64(len(b))
	h := xxP5
	if len(b) >= 32 {
		var v1, v2, v3, v4 uint64 = xxP1, xxP2, 0, 0
		v1 += xxP2
		v4 -= xxP1
		for ; len(b) >= 32; b = b[32:] {
			v1 = xxRound(v1, binary.LittleEndian.Uint64(b[0:8]))
			v2 = xxRound(v2, binary.LittleEndian.Uint64(b[8:16]))
			v3 = xxRound(v3, binary.LittleEndian.Uint64(b[16:24]))
			v4 = xxRound(v4, binary.LittleEndian.Uint64(b[24:32]))
		}
		h = bits.RotateLeft64(v1, 1) + bits.RotateLeft64(v2, 7) + bits.RotateLeft64(v3, 12) + bits.RotateLeft64(v4, 18)
		for _, v := range [4]uint64{v1, v2, v3, v4} {
			h = (h^xxRound(0, v))*xxP1 + xxP4
		}
	}
	h += n
	for ; len(b) >= 8; b = b[8:] {
		h = bits.RotateLeft64(h^xxRound(0, binary.LittleEndian.Uint64(b)), 27)*xxP1 + xxP4
	}
	if len(b) >= 4 {
		h = bits.RotateLeft64(h^uint64(le32(b))*xxP1, 23)*xxP2 + xxP3
		b = b[4:]
	}
	for _, x := range b {
		h = bits.RotateLeft64(h^uint64(x)*xxP5, 11) * xxP1
	}
	h = (h ^ h>>33) * xxP2
	h = (h ^ h>>29) * xxP3
	return h ^ h>>32
}

// ---------- numeric tables ----------
//
// Probabilities are 16 bit, P(bit = 1). The logistic domain ("stretch") is
// ln(p / (1 - p)): 8 fraction bits for model inputs, 14 for mixer output.
//
// exp and ln are built from + - * / only, so that every platform and every
// port computes the same table entries. The float64 conversions keep the Go
// compiler from fusing a product and a sum into one operation (it does so on
// arm64, ppc64le, riscv64 and s390x), which would round differently. A division
// by a power of two needs one, too: the compiler turns it into a product.

var (
	stretchTab [4096]int16
	squashTab  [4096]uint16 // 3074 entries are used; the size saves bounds checks
	costTab    [4096]uint32 // -log2(p) in 1/65536 bit
)

func detExp(x float64) float64 {
	y, r := float64(x/1024), 1.0
	for k := 12; k > 0; k-- {
		r = 1 + float64(float64(r*y)/float64(k))
	}
	for k := 0; k < 10; k++ {
		r = float64(r * r)
	}
	return r
}

// detLn uses Halley's method; |ln y| <= 10 converges well within 12 steps.
func detLn(y float64) float64 {
	z := 0.0
	for k := 0; k < 12; k++ {
		e := detExp(z)
		z += float64(float64(2*float64(y-e)) / float64(y+e))
	}
	return z
}

func roundD(v float64) int {
	if v < 0 {
		return -int(0.5 - v)
	}
	return int(v + 0.5)
}

var tablesOnce sync.Once

func initTables() {
	tablesOnce.Do(func() {
		ln2 := detLn(2.0)
		for i := range 4096 {
			p := float64(float64(float64(i)+0.5) / 4096)
			stretchTab[i] = int16(roundD(float64(detLn(float64(p/float64(1-p))) * 256)))
			costTab[i] = uint32(roundD(float64(float64(-detLn(p)/ln2) * 65536)))
		}
		for i := range 3074 {
			v := roundD(65536 / float64(1+detExp(float64(-(i-1536))/128)))
			squashTab[i] = uint16(min(v, 65535))
		}
		mixTables()
	})
}

func stretch16(p uint16) int32 { return int32(stretchTab[p>>4]) }

const sqMax = 12*16384 - 1

// squash14 is the inverse of stretch; x has 14 fraction bits, the result is 0..65535.
func squash14(x int32) int32 {
	x = min(x, sqMax)
	x = max(x, -sqMax)
	x += 12 * 16384
	i, f := uint32(x)>>7, x&127
	return (int32(squashTab[i&4095])*(128-f) + int32(squashTab[(i+1)&4095])*f) >> 7
}

// ---------- binary arithmetic coder ----------

const (
	rcEnc = iota // write
	rcDec        // read
	rcDry        // only add up the cost
)

type rc struct {
	low, rng, code uint64
	cost           uint64 // rcDry: accumulated cost in 1/65536 bit
	out            []byte // rcEnc
	in             []byte // rcDec
	ipos           int
	mode           int
}

func newEncoder() *rc { return &rc{mode: rcEnc, rng: math.MaxUint64} }
func newDecoder(in []byte) *rc {
	c := &rc{mode: rcDec, rng: math.MaxUint64, in: in}
	c.code = uint64(c.next32()) << 32
	c.code |= uint64(c.next32())
	return c
}

func (c *rc) next32() uint32 {
	if c.ipos+4 <= len(c.in) {
		v := binary.BigEndian.Uint32(c.in[c.ipos:])
		c.ipos += 4
		return v
	}
	var v uint32
	for range 4 {
		v <<= 8
		if c.ipos < len(c.in) {
			v |= uint32(c.in[c.ipos])
		} else if c.ipos >= len(c.in)+8 { // the encoder drops at most 4 zero bytes
			corrupt()
		}
		c.ipos++
	}
	return v
}
func (c *rc) refill() {
	c.rng <<= 32
	c.code = c.code<<32 | uint64(c.next32())
}
func (c *rc) carry() {
	for i := len(c.out) - 1; i >= 0; i-- {
		c.out[i]++
		if c.out[i] != 0 {
			break
		}
	}
}
func (c *rc) flush32() {
	c.out = binary.BigEndian.AppendUint32(c.out, uint32(c.low>>32))
	c.low <<= 32
	c.rng <<= 32
}

// finish completes the output of an encoder.
func (c *rc) finish() {
	if c.mode != rcEnc {
		return
	}
	v := c.low + 0xffffffff // any value in [low, low + range) will do
	if v < c.low {
		c.carry()
	}
	c.out = binary.BigEndian.AppendUint32(c.out, uint32(v>>32))
	for k := 0; k < 4 && len(c.out) > 0 && c.out[len(c.out)-1] == 0; k++ {
		c.out = c.out[:len(c.out)-1]
	}
}

// rcCost is the cost of coding `bit` in 1/65536 bit.
func rcCost(p1 uint32, bit int) uint32 {
	q := p1
	if bit == 0 {
		q = 65536 - p1
	}
	return costTab[min(q>>4, 4095)]
}

// decBit decodes a bit that is 1 with probability p1 / 65536, 0 < p1 < 65536.
func (c *rc) decBit(p1 uint32) int {
	bound := (c.rng >> 16) * uint64(p1)
	bit := 0
	if c.code < bound {
		c.rng = bound
		bit = 1
	} else {
		c.code -= bound
		c.rng -= bound
	}
	if c.rng < 1<<32 {
		c.refill()
	}
	return bit
}
func (c *rc) encBit(p1 uint32, bit int) {
	bound := (c.rng >> 16) * uint64(p1)
	if bit != 0 {
		c.rng = bound
	} else {
		c.low += bound
		c.rng -= bound
		if c.low < bound {
			c.carry()
		}
	}
	if c.rng < 1<<32 {
		c.flush32()
	}
}

// bit codes one bit in whatever mode the coder is; decoders ignore the argument.
func (c *rc) bit(p1 uint32, bit int) int {
	switch c.mode {
	case rcDec:
		return c.decBit(p1)
	case rcEnc:
		c.encBit(p1, bit)
	default:
		c.cost += uint64(rcCost(p1, bit))
	}
	return bit
}

// bits codes n <= 32 raw bits, high first.
func (c *rc) bits(n int, v uint32) uint32 {
	var r uint32
	for i := n - 1; i >= 0; i-- {
		r = r<<1 | uint32(c.bit(32768, int(v>>i&1)))
	}
	return r
}

// prob is an adaptive bit: the average of a fast and a slow estimate.
type prob struct{ fast, slow uint16 }

func probInit(p []prob) {
	for i := range p {
		p[i] = prob{32768, 32768}
	}
}
func (c *rc) prob(p *prob, bit int) int {
	p1 := (uint32(p.fast) + uint32(p.slow)) >> 1
	p1 = min(max(p1, 32), 65535-32)
	bit = c.bit(p1, bit)
	if bit != 0 {
		p.fast += (65535 - p.fast) >> 5
		p.slow += (65535 - p.slow) >> 8
	} else {
		p.fast -= p.fast >> 5
		p.slow -= p.slow >> 8
	}
	return bit
}

// tree codes an nbits-bit number; p has 1 << nbits entries.
func (c *rc) tree(p []prob, nbits, v int) int {
	r := 1
	for b := nbits - 1; b >= 0; b-- {
		r = r*2 + c.prob(&p[r], v>>b&1)
	}
	return r - 1<<nbits
}

// numModel codes numbers of unknown size: Elias-gamma style, adaptive.
type numModel struct{ len, top [40]prob }

func (m *numModel) init() {
	probInit(m.len[:])
	probInit(m.top[:])
}
func (c *rc) num(m *numModel, v uint32) uint32 { // v < 2^32 - 1
	u, r := v+1, uint32(1)
	n, i := bits.Len32(u)-1, 0
	for i < 31 && c.prob(&m.len[i], b2i(n > i)) != 0 {
		i++
	}
	for j := i - 1; j >= 0; j-- {
		b := int(u >> j & 1)
		if j == i-1 {
			b = c.prob(&m.top[i], b)
		} else {
			b = c.bit(32768, b)
		}
		r = r*2 + uint32(b)
	}
	return r - 1
}

// ---------- segments ----------

const seg = 32768

const (
	segGen = iota
	segMono
	segStereo
	segPix8
	segRaw
	segText // like segRaw, it has no parameter
	segKinds
)

// hint is a region known to be uncompressed pixels or audio (found by the parsers).
type hint struct {
	a, end int
	par    uint32
	kind   uint8
}
