package scheat

// Sampled signals: audio, sensor data, medical images, photographs.
// Predict the next sample with RLS, then code the error adaptively.
// Counterpart of c/src/sampled.c.

import "math/bits"

// Parameter of segMono / segStereo segments:
//
//	bits 0-12  image width in samples (mono only; 0: not an image)
//	bit  13    big-endian samples
//	bit  14    24-bit samples instead of 16
//	bits 15-17 offset of the first complete sample (frame) in the segment
//
// segPix8: pixPar(row, class)
const (
	sigWMax       = 4096
	sigBE         = 1 << 13
	sig24         = 1 << 14
	sigPhaseShift = 15
	sigPhaseMask  = 1<<sigPhaseShift - 1 // everything but the phase
)

const (
	nCtx   = 104
	nLen   = 28
	monoN  = 20 // past samples used for one channel
	ownN   = 20 // two channels: from the same channel ...
	otherN = 12 // ... and from the other one
	imgL   = 8  // images: pixels to the left,
	imgUp  = 3  // +-3 around the pixel above,
	imgUp2 = 2  // +-2 around the pixel two rows above
)

// history is the list of the last samples of a channel, most recent first.
// It moves down through a longer array, so that it rarely has to be copied.
type history struct {
	v  [32 * rlsMax]float64
	at int
}

func (h *history) last(n int) []float64 { return h.v[h.at : h.at+n] }
func (h *history) push(x float64) {
	if h.at == 0 {
		h.at = len(h.v) - rlsMax
		copy(h.v[h.at:], h.v[:rlsMax])
	}
	h.at--
	h.v[h.at] = x
}

// channel is one independent model per kind of signal.
type channel struct {
	r    [4]rls
	past [2]history
	avg  [4]int32 // mean |error|, 8 fraction bits
	err  [pixErr]uint16
	len  [nCtx][nLen]prob
	man  [nCtx][nLen][8]prob
	low  [nLen][nLen]prob
}

// sig is the signal coder.
type sig struct {
	lim int
	k   [segKinds]*channel
}

func (g *sig) channel(kind int) *channel {
	if k := g.k[kind]; k != nil {
		return k
	}
	k := &channel{}
	g.k[kind] = k
	for i := range k.r {
		k.r[i].init(monoN)
		k.avg[i] = 16 << 8
	}
	for i := range k.len {
		probInit(k.len[i][:])
		for j := range k.man[i] {
			probInit(k.man[i][j][:])
		}
	}
	for i := range k.low {
		probInit(k.low[i][:])
	}
	return k
}

// sigFrame is the size of one sample of every channel in bytes.
func sigFrame(kind int, par uint32) uint32 {
	f := uint32(2)
	if par&sig24 != 0 {
		f = 3
	}
	if kind == segStereo {
		f *= 2
	}
	return f
}

func sigParOK(kind int, par uint32) bool {
	if kind == segPix8 {
		return par>>14 >= 1 && par>>14 <= 3 && par&16383 >= 32
	}
	w, ph := par&8191, par>>15
	if par>>18 != 0 || ph >= sigFrame(kind, par) {
		return false
	}
	if w != 0 && (kind != segMono || w < 32 || w > sigWMax || par&sig24 != 0) {
		return false
	}
	return true
}

// sizeCtx is a context from the expected size of the error: four steps per octave.
func sizeCtx(avg int32) int {
	v := uint32(avg) + 64
	n := bits.Len32(v) - 1
	return (n-6)*4 + int(v>>(n-2)&3)
}

func (k *channel) residual(c *rc, ctx int, v uint32) uint32 {
	u, r := v+1, uint32(1)
	n, i, node := bits.Len32(u)-1, 0, 1
	ln := &k.len[ctx]
	for i < nLen-1 && c.prob(&ln[i], b2i(n > i)) != 0 {
		i++
	}
	n = i
	man, low := &k.man[ctx][n], &k.low[n]
	for i = n - 1; i >= 0; i-- {
		b := int(u >> i & 1)
		if node < 8 {
			b = c.prob(&man[node], b)
			node = node*2 + b
		} else {
			b = c.prob(&low[i], b)
		}
		r = r*2 + uint32(b)
	}
	return r - 1
}

func zigzag(e int32) uint32 {
	if e >= 0 {
		return uint32(e) * 2
	}
	return uint32(-int64(e))*2 - 1
}
func unzigzag(z uint32) int32 {
	if z&1 != 0 {
		return -int32((z + 1) / 2)
	}
	return int32(z / 2)
}

func (k *channel) track(ch, t int, e int32) {
	m := abs32(e)
	k.err[t&(pixErr-1)] = uint16(min(m, 65535))
	m = min(m, 4194303)
	k.avg[ch] += (m<<8 - k.avg[ch] + 8) >> 4
}

func (k *channel) codePixels(c *rc, s []byte, a, end, row, bpp, lim int) {
	off := newPixOffsets(row, bpp)
	dec := c.mode == rcDec
	for ; a < end; a++ {
		ch := a % bpp
		pd := pixPredict(&k.r[ch], s, a, lim, off)
		pred, x, ea := int32(pd+0.5), int32(0), k.avg[ch]
		if !dec {
			x = int32(s[a])
		}
		if a >= lim+row+bpp {
			ea = (ea + pixEnergy(&k.err, a, row, bpp)*32) / 2
		}
		z := k.residual(c, sizeCtx(ea), zigzag(x-pred))
		if dec {
			x = (pred + unzigzag(z)) & 255
			s[a] = byte(x)
		}
		k.track(ch, a, x-pred)
		k.r[ch].update(float64(x) - pd)
	}
}

func getSample(p []byte, par uint32) int32 {
	if par&sig24 != 0 {
		v := uint32(p[2])<<16 | uint32(p[1])<<8 | uint32(p[0])
		if par&sigBE != 0 {
			v = uint32(p[0])<<16 | uint32(p[1])<<8 | uint32(p[2])
		}
		return int32(v^0x800000) - 0x800000
	}
	if par&sigBE != 0 {
		return int32(int16(be16(p)))
	}
	return int32(int16(le16(p)))
}
func putSample(p []byte, par uint32, x int32) {
	n := 2
	if par&sig24 != 0 {
		n = 3
	}
	for i := range n {
		at := i
		if par&sigBE != 0 {
			at = n - 1 - i
		}
		p[at] = byte(uint32(x) >> (8 * i))
	}
}
func rawBytes(c *rc, s []byte) {
	for i := range s {
		v := c.bits(8, uint32(s[i]))
		if c.mode == rcDec {
			s[i] = byte(v)
		}
	}
}

// code codes s[a, end); s must hold everything since the last call with cont = false.
// cont: this range directly follows the previous one, with the same parameters.
func (g *sig) code(c *rc, s []byte, a, end, kind int, par uint32, cont bool) {
	k := g.channel(kind)
	if !cont {
		g.lim = a
	}
	lim := g.lim // earlier bytes belong to something else
	if kind == segPix8 {
		k.codePixels(c, s, a, end, int(par&16383), pixBpp[par>>14], lim)
		return
	}

	w, nch, top := 2, 1, int32(32767)
	if par&sig24 != 0 {
		w, top = 3, 8388607
	}
	if kind == segStereo {
		nch = 2
	}
	frame, row := w*nch, int(par&8191)*w
	own, n := monoN, monoN
	if nch == 2 {
		own, n = ownN, ownN+otherN
	} else if row != 0 {
		own, n = imgL, imgL+2*imgUp+1+2*imgUp2+1
	}
	dec := c.mode == rcDec
	// a segment may start in the middle of a sample
	first := min(a+int(par>>15), end)
	last := first + (end-first)/frame*frame
	rawBytes(c, s[a:first])
	for i := range nch {
		if k.r[i].n != n {
			k.r[i].init(n)
		}
	}
	t := first / w // sample number, only used relative to itself
	ch := 0
	for a = first; a < last; a, t = a+w, t+1 {
		r, ea := &k.r[ch], k.avg[ch]
		copy(r.h[:own], k.past[ch].last(own))
		if nch == 2 {
			copy(r.h[ownN:ownN+otherN], k.past[1-ch].last(otherN))
		} else if row != 0 {
			h := r.h[imgL : imgL+2*imgUp+1+2*imgUp2+1]
			def := k.past[0].last(1)[0]
			i := 0
			for d := imgUp; d >= -imgUp; d-- { // a + d samples, one row up
				h[i] = def
				if back := row - d*w; a >= lim+back {
					h[i] = float64(getSample(s[a-back:], par))
				}
				i++
			}
			for d := imgUp2; d >= -imgUp2; d-- {
				h[i] = def
				if back := 2*row - d*w; a >= lim+back {
					h[i] = float64(getSample(s[a-back:], par))
				}
				i++
			}
			if a >= lim+row+w {
				W := row / w
				ea = (ea + (int32(k.err[(t-W)&(pixErr-1)])*2+int32(k.err[(t-W-1)&(pixErr-1)])+int32(k.err[(t-W+1)&(pixErr-1)]))*64) / 2
			}
		}
		pd := r.predict()
		if !(pd > -float64(top)-1) {
			pd = -float64(top) - 1
		}
		if pd > float64(top) {
			pd = float64(top)
		}
		pred := int32(pd+8388608.5) - 8388608
		x := int32(0)
		if !dec {
			x = getSample(s[a:], par)
		}
		z := k.residual(c, sizeCtx(ea), zigzag(x-pred))
		if dec {
			putSample(s[a:], par, pred+unzigzag(z))
			x = getSample(s[a:], par)
		}
		k.track(ch, t, x-pred)
		r.update(float64(x) - pd)
		k.past[ch].push(float64(x))
		if nch == 2 {
			ch ^= 1
		}
	}
	rawBytes(c, s[last:end])
}
