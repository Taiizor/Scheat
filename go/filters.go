package scheat

// Branch filter for executables, and removal of long repeats.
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

type codeRegion struct{ a, len, arch int }

func filterX86(p []byte, inverse bool) {
	step := func(i int) {
		q := p[i : i+5 : i+5]
		if q[0]&254 == 0xe8 && (q[4]+1)&254 == 0 {
			v := uint32(q[1]) | uint32(q[2])<<8 | uint32(q[3])<<16
			if inverse {
				v -= uint32(i)
			} else {
				v += uint32(i)
			}
			q[1], q[2], q[3] = byte(v), byte(v>>8), byte(v>>16)
		}
	}
	// the encoder walks backwards, the decoder forwards: each sees what the other saw
	if inverse {
		for i := 0; i <= len(p)-5; i++ {
			step(i)
		}
	} else {
		for i := len(p) - 5; i >= 0; i-- {
			step(i)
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
func filterCode(p []byte, arch int, inverse bool) {
	if arch == archX86 {
		filterX86(p, inverse)
	} else {
		filterARM64(p, inverse)
	}
}

// codeRegions finds the machine code in the program that starts at p. Offsets
// read from the data are int64: they may be anything up to 2^32.
func codeRegions(p []byte) (out []codeRegion) {
	const most = 96
	m := int64(len(p))
	add := func(off, ln int64, arch int) {
		if off <= m && ln <= m-off {
			out = append(out, codeRegion{int(off), int(ln), arch})
		}
	}
	u32 := func(o int64) int64 { return int64(le32(p[o:])) }
	switch {
	case p[0] == 'M' && p[1] == 'Z': // Windows: PE
		pe := u32(60)
		if pe < 64 || pe > 4096 || pe+24 > m || string(p[pe:pe+4]) != "PE\x00\x00" {
			return nil
		}
		mach, ns, opt := le16(p[pe+4:]), int64(le16(p[pe+6:])), int64(le16(p[pe+20:]))
		arch := 0
		switch mach {
		case 0x14c, 0x8664:
			arch = archX86
		case 0xaa64:
			arch = archARM64
		}
		for k := int64(0); arch != 0 && k < ns && k < 96 && len(out) < most; k++ {
			s := pe + 24 + opt + 40*k
			if s+40 > m {
				break
			}
			if u32(s+36)&0x20 != 0 { // IMAGE_SCN_CNT_CODE
				add(u32(s+20), u32(s+16), arch)
			}
		}
	case string(p[:4]) == "\x7fELF" && p[5] == 1: // Linux and others: little-endian ELF
		arch := 0
		switch le16(p[18:]) {
		case 3, 62:
			arch = archX86
		case 183:
			arch = archARM64
		}
		// offsets of the fields in the 32-bit and the 64-bit format
		phAt, esAt, cntAt, flagsAt, offAt, lenAt := int64(28), int64(42), int64(44), int64(24), int64(4), int64(16)
		if p[4] == 2 {
			phAt, esAt, cntAt, flagsAt, offAt, lenAt = 32, 54, 56, 4, 8, 32
		}
		ph, es, cnt := u32(phAt), int64(le16(p[esAt:])), int64(le16(p[cntAt:]))
		for k := int64(0); arch != 0 && k < cnt && k < 64 && len(out) < most; k++ {
			s := ph + es*k
			if es < 32 || s+56 > m {
				break
			}
			if u32(s) == 1 && u32(s+flagsAt)&1 != 0 { // PT_LOAD, executable
				add(u32(s+offAt), u32(s+lenAt), arch)
			}
		}
	case le32(p) == 0xfeedfacf: // macOS: 64-bit Mach-O
		cmds, arch := u32(16), 0
		switch u32(4) {
		case 0x01000007:
			arch = archX86
		case 0x0100000c:
			arch = archARM64
		}
		s := int64(32)
		for k := int64(0); arch != 0 && k < cmds && k < 64 && len(out) < most; k++ {
			if s+72 > m {
				break
			}
			l := u32(s + 4)
			if u32(s) == 0x19 && string(p[s+8:s+15]) == "__TEXT\x00" {
				add(u32(s+40), u32(s+48), arch)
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
				filterCode(b[x.a:x.a+x.len], x.arch, false)
				list.varint(uint64(x.a - end))
				list.varint(uint64(x.len)<<2 | uint64(x.arch))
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
		arch := int(v & 3)
		if arch != archX86 && arch != archARM64 {
			corrupt()
		}
		a := end + int(gap)
		end = a + int(ln)
		filterCode(b[a:end], arch, true)
	}
	if r.pos != len(side) {
		corrupt()
	}
}

// ---------- long repeats ----------
//
// Blocks are coded in parallel and cannot see each other. Copies of dedupMin
// bytes or more are therefore taken out first, wherever they are.

const (
	dedupMin   = 2048
	dedupBlock = 64 // one anchor per block; matches are found at any offset
	dedupMul   = 0x2F0B4C47
)

func worthAnchoring(p []byte) bool { // runs and simple patterns compress well anyway
	var seen [8]uint32
	d := 0
	for _, x := range p[:dedupBlock] {
		if m := uint32(1) << (x & 31); seen[x>>5]&m == 0 {
			seen[x>>5] |= m
			d++
		}
	}
	return d >= 12
}

// dedupForward returns false if there is nothing to do; out and side are then unused.
func dedupForward(b []byte, out, side *buf, h *hints) bool {
	n := len(b)
	if n < 2*dedupMin {
		return false
	}
	bits := 10
	for bits < 22 && dedupBlock<<bits < 2*uint64(n) {
		bits++
	}
	tab := make([]uint32, 1<<bits) // block number + 1
	top, roll := uint32(1), uint32(0)
	for range dedupBlock - 1 {
		top *= dedupMul
	}
	var ed []edit
	var list buf
	done, pos := 0, 0
	quiet := 0 // no lookups before this position
	fresh := true
	for pos+dedupBlock <= n {
		if fresh {
			roll = 0
			for _, x := range b[pos : pos+dedupBlock] {
				roll = roll*dedupMul + uint32(x) + 1
			}
			fresh = false
		}
		slot := &tab[roll*0x9E3779B1>>(32-bits)]
		if *slot != 0 && pos >= quiet {
			src, a := int(*slot-1)*dedupBlock, pos
			dist := pos - src // source and copy must not overlap
			if dist >= dedupMin && bytes.Equal(b[src:src+dedupBlock], b[pos:pos+dedupBlock]) {
				l := dedupBlock + matchLen(b[src+dedupBlock:], b[pos+dedupBlock:], min(dist, n-pos)-dedupBlock)
				for l < dist && a > done && src > 0 && b[src-1] == b[a-1] {
					a--
					src--
					l++
				}
				// pictures and sound lose their geometry if parts disappear
				if l >= dedupMin && (l >= 4*seg || h.at(a, a+min(l, seg)) == nil) {
					list.varint(uint64(a - done))
					list.varint(uint64(l - dedupMin))
					list.varint(uint64(a - src))
					ed = append(ed, edit{a, l, 0})
					done = a + l
					pos = done
					fresh = true
					continue
				}
				quiet = a + l // do not measure the same match again
			}
		}
		if pos%dedupBlock == 0 && worthAnchoring(b[pos:]) {
			*slot = uint32(pos/dedupBlock) + 1
		}
		if pos+dedupBlock < n {
			roll = (roll-(uint32(b[pos])+1)*top)*dedupMul + uint32(b[pos+dedupBlock]) + 1
		}
		pos++
	}
	if len(ed) == 0 {
		return false
	}
	p := 0
	for _, x := range ed {
		out.put(b[p:x.at])
		p = x.at + x.del
	}
	out.put(b[p:])
	side.varint(uint64(len(ed)))
	side.put(list.b)
	h.remap(ed)
	return true
}

// dedupInverse fills out from the shortened data t.
func dedupInverse(t, side, out []byte) {
	r := rd{b: side}
	o, p := 0, 0
	for k := r.varint(); k != 0; k-- {
		gap, ln, dist := r.varint(), r.varint(), r.varint()
		if gap > uint64(len(t)-p) || gap > uint64(len(out)-o) || ln > 1<<32 {
			corrupt()
		}
		ln += dedupMin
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
