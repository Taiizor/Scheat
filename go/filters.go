package scheat

// Branch filter for ARM64 executables, and removal of long repeats.
// Counterpart of c/src/filters.c.

import (
	"bytes"
	"encoding/binary"
	"slices"
)

// ---------- branch filter ----------
//
// Calls and jumps hold distances relative to their own position. Turned into
// absolute targets, calls of the same function look the same everywhere.

const (
	archX86   = 1
	archARM64 = 2
)

type codeRegion struct{ a, len int }

// x86Inverse is only for archives made before 1.2; now the split layer does this
// better. The encoder walked backwards.
func x86Inverse(p []byte) {
	for i := 0; i <= len(p)-5; i++ {
		q := p[i : i+5 : i+5]
		if q[0]&254 == 0xe8 && (q[4]+1)&254 == 0 {
			v := uint32(q[1]) | uint32(q[2])<<8 | uint32(q[3])<<16
			v -= uint32(i)
			q[1], q[2], q[3] = byte(v), byte(v>>8), byte(v>>16)
		}
	}
}
func filterARM64(p []byte, inverse bool) {
	for i := 0; i+4 <= len(p); i += 4 {
		v := le32(p[i:])
		if v>>26 != 0x25 { // BL
			continue
		}
		if inverse {
			v -= uint32(i >> 2)
		} else {
			v += uint32(i >> 2)
		}
		binary.LittleEndian.PutUint32(p[i:], 0x25<<26|v&0x3ffffff)
	}
}

// codeRegions finds the machine code in the ARM64 program that starts at p. It
// may be cut off by the end of the data. Offsets read from the data are int64:
// they may be anything up to 2^32.
func codeRegions(p []byte) (out []codeRegion) {
	const most = 96
	m := int64(len(p))
	add := func(off, ln int64) {
		if off <= m {
			out = append(out, codeRegion{int(off), int(min(ln, m-off))})
		}
	}
	u32 := func(o int64) int64 { return int64(le32(p[o:])) }
	switch {
	case p[0] == 'M' && p[1] == 'Z': // Windows: PE
		pe := u32(60)
		if pe < 64 || pe > 4096 || pe+24 > m || string(p[pe:pe+4]) != "PE\x00\x00" {
			return nil
		}
		if le16(p[pe+4:]) != 0xaa64 {
			return nil
		}
		ns, opt := int64(le16(p[pe+6:])), int64(le16(p[pe+20:]))
		for k := int64(0); k < ns && k < 96 && len(out) < most; k++ {
			s := pe + 24 + opt + 40*k
			if s+40 > m {
				break
			}
			if u32(s+36)&0x20 != 0 { // IMAGE_SCN_CNT_CODE
				add(u32(s+20), u32(s+16))
			}
		}
	case string(p[:4]) == "\x7fELF" && p[5] == 1: // Linux and others: little-endian ELF
		if le16(p[18:]) != 183 {
			return nil
		}
		// offsets of the fields in the 32-bit and the 64-bit format
		phAt, esAt, cntAt, flagsAt, offAt, lenAt := int64(28), int64(42), int64(44), int64(24), int64(4), int64(16)
		if p[4] == 2 {
			phAt, esAt, cntAt, flagsAt, offAt, lenAt = 32, 54, 56, 4, 8, 32
		}
		ph, es, cnt := u32(phAt), int64(le16(p[esAt:])), int64(le16(p[cntAt:]))
		for k := int64(0); k < cnt && k < 64 && len(out) < most; k++ {
			s := ph + es*k
			if es < 32 || s+56 > m {
				break
			}
			if u32(s) == 1 && u32(s+flagsAt)&1 != 0 { // PT_LOAD, executable
				add(u32(s+offAt), u32(s+lenAt))
			}
		}
	case le32(p) == 0xfeedfacf: // macOS: 64-bit Mach-O
		if u32(4) != 0x0100000c {
			return nil
		}
		cmds := u32(16)
		s := int64(32)
		for k := int64(0); k < cmds && k < 64 && len(out) < most; k++ {
			if s+72 > m {
				break
			}
			l := u32(s + 4)
			if u32(s) == 0x19 && string(p[s+8:s+15]) == "__TEXT\x00" {
				add(u32(s+40), u32(s+48))
			}
			if l < 8 || l > m-s {
				break
			}
			s += l
		}
	}
	return out
}

// branchForward returns the filtered data, or nil if there is nothing to do. It
// works in place if the data is owned; otherwise on a copy.
func branchForward(b []byte, owned bool, side *buf) []byte {
	end, regions := 0, uint64(0)
	var list buf
	for i := 0; i+256 < len(b); {
		skip := 0
		if (b[i] == 'M' && b[i+1] == 'Z') || (b[i] == 0x7f && b[i+1] == 'E') || (b[i] == 0xcf && b[i+1] == 0xfa) {
			c := codeRegions(b[i:])
			for _, x := range c {
				skip = max(skip, x.a+x.len)
			}
			for _, x := range c {
				x.a += i
				if x.a < end || x.len < 64 { // regions must be ordered and disjoint
					continue
				}
				if !owned { // never touch the caller's data
					b, owned = slices.Clone(b), true
				}
				filterARM64(b[x.a:x.a+x.len], false)
				list.varint(uint64(x.a - end))
				list.varint(uint64(x.len)<<2 | archARM64)
				end = x.a + x.len
				regions++
			}
		}
		i += max(skip, 1)
	}
	if regions == 0 {
		return nil
	}
	side.varint(regions)
	side.put(list.b)
	return b
}
func branchInverse(b, side []byte) {
	r := rd{b: side}
	end := 0
	for k := r.varint(); k != 0; k-- {
		gap, v := r.varint(), r.varint()
		ln, left := v>>2, uint64(len(b)-end)
		if gap > left || ln > left-gap {
			corrupt()
		}
		a := end + int(gap)
		end = a + int(ln)
		switch v & 3 {
		case archX86:
			x86Inverse(b[a:end])
		case archARM64:
			filterARM64(b[a:end], true)
		default:
			corrupt()
		}
	}
	if r.pos != len(side) {
		corrupt()
	}
}

// ---------- long repeats ----------
//
// Groups are coded in parallel and cannot see each other, so long copies of
// earlier data are taken out first. Copies the coder would find itself are
// better left to it, unless they are very long.

const (
	dedupMin    = 2048 // smallest copy in the old layout
	nearMin     = 8192 // if the coder sees the source, too: it needs few bits for a copy
	shortMin    = 256  // if it probably does not, or in machine code and other binary data
	dedupAnchor = 32   // one anchor per block of this size; matches are found at any offset
	dedupAlign  = 4    // what is left must not lose its alignment
	dedupMul    = 0x2F0B4C47
)

func worthAnchoring(p []byte) bool { // runs and simple patterns compress well anyway
	var seen [8]uint32
	d := 0
	for _, x := range p[:dedupAnchor] {
		if m := uint32(1) << (x & 31); seen[x>>5]&m == 0 {
			seen[x>>5] |= m
			d++
		}
	}
	return d >= 8
}
func isText(p []byte) bool {
	t := 0
	for _, x := range p[:dedupAnchor] {
		t += b2i(x >= 32 && x < 127 || x == 10 || x == 13 || x == 9)
	}
	return t >= dedupAnchor-dedupAnchor/8
}

// copyModel codes copies in the new layout.
type copyModel struct {
	gap, len, dist numModel
	same           prob
	last           uint32
}

func newCopyModel() *copyModel {
	m := &copyModel{same: prob{32768, 32768}}
	m.gap.init()
	m.len.init()
	m.dist.init()
	return m
}

// code: ln is in units of dedupAlign beyond shortMin.
func (m *copyModel) code(c *rc, gap, ln, dist uint32) (uint32, uint32, uint32) {
	gap = c.num(&m.gap, gap)
	ln = c.num(&m.len, ln)
	if c.prob(&m.same, b2i(dist == m.last)) == 0 {
		m.last = c.num(&m.dist, dist)
	}
	return gap, ln, m.last
}

// dedupForward returns the kind of layer, 0 if there is nothing to do; out and
// side are then unused. groups: how many the coder will probably form.
func dedupForward(b []byte, groups int, out, side *buf, h *hints) int {
	n := len(b)
	if n < 2*dedupMin {
		return 0
	}
	bits := 10
	for bits < 23 && dedupAnchor<<bits < 2*uint64(n) {
		bits++
	}
	tab := make([]uint32, 1<<bits) // block number + 1
	zone := n
	if groups > 1 {
		zone = n/groups + 1
	}
	top, roll := uint32(1), uint32(0)
	for range dedupAnchor - 1 {
		top *= dedupMul
	}
	type found struct{ at, src, len int }
	var copies []found
	layer := layerDedup
	done, pos := 0, 0
	quiet := 0 // no lookups before this position
	fresh := true
	for pos+dedupAnchor <= n {
		if fresh {
			roll = 0
			for _, x := range b[pos : pos+dedupAnchor] {
				roll = roll*dedupMul + uint32(x) + 1
			}
			fresh = false
		}
		slot := &tab[roll*0x9E3779B1>>(32-bits)]
		if *slot != 0 && pos >= quiet {
			src, a := int(*slot-1)*dedupAnchor, pos
			dist := pos - src // source and copy must not overlap
			if dist >= dedupMin && bytes.Equal(b[src:src+dedupAnchor], b[pos:pos+dedupAnchor]) {
				l := dedupAnchor + matchLen(b[src+dedupAnchor:], b[pos+dedupAnchor:], min(dist, n-pos)-dedupAnchor)
				for l < dist && a > done && src > 0 && b[src-1] == b[a-1] {
					a--
					src--
					l++
				}
				l -= l % dedupAlign
				least := nearMin
				if zone < n && (src/zone != a/zone || !isText(b[pos:])) {
					least = shortMin
				}
				// pictures and sound lose their geometry if parts disappear
				if l >= least && (l >= 4*seg || h.at(a, a+min(l, seg)) == nil) {
					copies = append(copies, found{a, src, l})
					if l < dedupMin {
						layer = layerCopies
					}
					done = a + l
					pos = done
					fresh = true
					continue
				}
				quiet = a + l // do not measure the same match again
			}
		}
		if pos%dedupAnchor == 0 && worthAnchoring(b[pos:]) {
			*slot = uint32(pos/dedupAnchor) + 1
		}
		if pos+dedupAnchor < n {
			roll = (roll-(uint32(b[pos])+1)*top)*dedupMul + uint32(b[pos+dedupAnchor]) + 1
		}
		pos++
	}
	if len(copies) == 0 {
		return 0
	}
	c, m := newEncoder(), newCopyModel()
	ed := make([]edit, len(copies))
	p := 0
	side.varint(uint64(len(copies)))
	for i, x := range copies {
		out.put(b[p:x.at])
		if layer == layerCopies {
			m.code(c, uint32(x.at-p), uint32((x.len-shortMin)/dedupAlign), uint32(x.at-x.src))
		} else {
			side.varint(uint64(x.at - p))
			side.varint(uint64(x.len - dedupMin))
			side.varint(uint64(x.at - x.src))
		}
		ed[i] = edit{x.at, x.len, 0}
		p = x.at + x.len
	}
	out.put(b[p:])
	if layer == layerCopies {
		c.finish()
		side.put(c.out)
	}
	h.remap(ed)
	return layer
}

// dedupInverse fills out from the shortened data t.
func dedupInverse(layer int, t, side, out []byte) {
	r := rd{b: side}
	o, p := 0, 0
	k := r.varint()
	var c *rc
	var m *copyModel
	if layer == layerCopies {
		if k > uint64(len(out)/shortMin) {
			corrupt()
		}
		c, m = newDecoder(side[r.pos:]), newCopyModel()
		r.pos = len(side)
	}
	for ; k != 0; k-- {
		var gap, ln, dist uint64
		if c != nil {
			g, l, d := m.code(c, 0, 0, 0)
			gap, ln, dist = uint64(g), uint64(l)*dedupAlign+shortMin, uint64(d)
		} else {
			gap, ln, dist = r.varint(), r.varint(), r.varint()
			if ln > 1<<32 {
				corrupt()
			}
			ln += dedupMin
		}
		if gap > uint64(len(t)-p) || gap > uint64(len(out)-o) {
			corrupt()
		}
		o += copy(out[o:], t[p:p+int(gap)])
		p += int(gap)
		if ln > uint64(len(out)-o) || dist > uint64(o) || dist < ln {
			corrupt()
		}
		o += copy(out[o:], out[o-int(dist):o-int(dist)+int(ln)])
	}
	if len(t)-p != len(out)-o || r.pos != len(side) {
		corrupt()
	}
	copy(out[o:], t[p:])
}
