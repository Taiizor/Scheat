package scheat

// Recursive least squares: a linear predictor that keeps re-fitting itself.
// Counterpart of c/src/rls.h.
//
// This is the only floating point code besides the construction of the numeric
// tables. Only + - * / and comparisons on float64 are used, in a fixed order,
// so that every conforming platform computes bit-identical predictions.
//
// EVERY PRODUCT IS WRAPPED IN float64(...). Without the conversion the Go
// compiler may fuse x*y + z into one operation with a single rounding, and
// does so on arm64, ppc64le, riscv64 and s390x. Do not remove any of them. (A
// division by a power of two counts as a product: the compiler makes it one.)

const (
	rlsMax       = 32
	rlsLambda    = 0.998
	rlsInvLambda = 1.002004008016032 // the double nearest to 1 / 0.998 (Go would evaluate 1/0.998 exactly)
)

// rls holds the state. The matrix p is symmetric at all times (the C code
// copies one half over the other after every update), so only the part on and
// below the diagonal is kept here: p[i][j] with j <= i.
type rls struct {
	n    int
	w, h [rlsMax]float64
	p    [rlsMax][rlsMax]float64
}

func (r *rls) init(n int) {
	r.n = n
	r.w = [rlsMax]float64{0: 1}
	r.p = [rlsMax][rlsMax]float64{}
	for i := range r.p {
		r.p[i][i] = 1
	}
}

func (r *rls) predict() float64 {
	s := 0.0
	w, h := r.w[:r.n], r.h[:r.n]
	for i, x := range w {
		s += float64(x * h[i])
	}
	return s
}

// gain computes g = p * h. Every g[i] is the sum over j = 0, 1, ... n-1 of
// p[j][i] * h[j], added up in exactly this order, starting from zero.
//
// Row j of the lower half contributes to g[j] (the first terms of its sum) and
// to every earlier g[k] (the term number j of that sum): going down row by row
// meets the order above. Four rows are done at a time.
func (r *rls) gain(g *[rlsMax]float64) {
	n, h := r.n, &r.h
	j := 0
	for ; j+4 <= n && j+4 <= rlsMax; j += 4 {
		h0, h1, h2, h3 := h[j], h[j+1], h[j+2], h[j+3]
		var s0, s1, s2, s3 float64
		p0, p1, p2, p3 := &r.p[j], &r.p[j+1], &r.p[j+2], &r.p[j+3]
		for k := 0; k < j && k < rlsMax; k++ {
			a0, a1, a2, a3, x := p0[k], p1[k], p2[k], p3[k], h[k]
			g[k] = g[k] + float64(a0*h0) + float64(a1*h1) + float64(a2*h2) + float64(a3*h3)
			s0 += float64(a0 * x)
			s1 += float64(a1 * x)
			s2 += float64(a2 * x)
			s3 += float64(a3 * x)
		}
		// the 4 x 4 block on the diagonal
		p10, p20, p30, p21, p31, p32 := p1[j], p2[j], p3[j], p2[j+1], p3[j+1], p3[j+2]
		g[j] = s0 + float64(p0[j]*h0) + float64(p10*h1) + float64(p20*h2) + float64(p30*h3)
		g[j+1] = s1 + float64(p10*h0) + float64(p1[j+1]*h1) + float64(p21*h2) + float64(p31*h3)
		g[j+2] = s2 + float64(p20*h0) + float64(p21*h1) + float64(p2[j+2]*h2) + float64(p32*h3)
		g[j+3] = s3 + float64(p30*h0) + float64(p31*h1) + float64(p32*h2) + float64(p3[j+3]*h3)
	}
	for ; j < n && j < rlsMax; j++ {
		s, hj, pj := 0.0, h[j], &r.p[j]
		for k := 0; k < j && k < rlsMax; k++ {
			g[k] += float64(pj[k] * hj)
			s += float64(pj[k] * h[k])
		}
		g[j] = s + float64(pj[j]*hj)
	}
}

func (r *rls) update(err float64) {
	var g [rlsMax]float64
	r.gain(&g)
	n := r.n
	d := float64(rlsLambda)
	h, gn := r.h[:n], g[:n]
	for i, x := range h {
		d += float64(x * gn[i])
	}
	w := r.w[:n]
	for i := range w {
		w[i] += float64(float64(gn[i]*err) / d)
	}
	tr := 0.0
	for i, gi := range gn {
		k := float64(gi / d)
		pi := r.p[i][:i+1]
		gg := g[:len(pi)]
		for j, x := range pi {
			pi[j] = float64(float64(x-float64(k*gg[j])) * rlsInvLambda)
		}
		tr += pi[i]
	}
	// start over if it degenerates; the decoder does so at the same moment
	if !(tr > 0 && tr < 1e9) || !(r.w[0] > -1e6 && r.w[0] < 1e6) {
		r.init(n)
	}
}

// ---------- 8-bit pixels: rows of `row` bytes, `bpp` bytes per pixel ----------

const pixErr = 32768 // ring of recent prediction errors; longer than any row

type pixOffsets struct {
	off [24]int
	n   int
}

func newPixOffsets(row, bpp int) *pixOffsets {
	o := &pixOffsets{}
	add := func(v ...int) { o.n += copy(o.off[o.n:], v) }
	add(bpp, 2*bpp, row, row+bpp, row-bpp, 2*row, row-2*bpp, 2*row-bpp)
	if bpp == 1 {
		add(3*bpp, row+2*bpp)
	}
	for k := 1; k < bpp; k++ {
		add(k, row+k, bpp+k)
	}
	return o
}

func pixPredict(r *rls, s []byte, pos, lim int, o *pixOffsets) float64 {
	if r.n != o.n+1 {
		r.init(o.n + 1)
	}
	def := 128.0
	if pos > lim {
		def = float64(s[pos-1])
	}
	for i, d := range o.off[:o.n] {
		v := def
		if pos >= lim+d {
			v = float64(s[pos-d])
		}
		r.h[i&(rlsMax-1)] = v - 128
	}
	r.h[o.n] = 16
	pd := r.predict() + 128
	if !(pd > 0) {
		return 0
	}
	if pd > 255 {
		return 255
	}
	return pd
}

// pixEnergy is 8 x the mean prediction error around pos.
func pixEnergy(er *[pixErr]uint16, pos, row, bpp int) int32 {
	return int32(er[(pos-row)&(pixErr-1)])*2 + int32(er[(pos-row-bpp)&(pixErr-1)]) + int32(er[(pos-row+bpp)&(pixErr-1)]) +
		int32(er[(pos-bpp)&(pixErr-1)])*3 + int32(er[(pos-1)&(pixErr-1)])
}

var pixBpp = [4]int{0, 1, 3, 4} // top two bits of a pixel parameter

const pixRowMax = 16383

func pixPar(row, cls int) uint32 { return uint32(cls)<<14 | uint32(row) }
