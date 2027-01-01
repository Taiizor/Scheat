package scheat

import "math"

// Burrows-Wheeler transform: suffix sorting by induction (Nong, Zhang, Chan), a
// model for the result, and the way back, from eight places at once.
// Counterpart of c/src/bwt.c.
//
// For prose, databases and the like, where it needs a tenth of the time of
// context mixing for about the same size. A block is sorted as a whole, and its
// result is coded in independent sections.

const (
	bwtBlock   = 2048 // segments: 64 MB
	bwtSection = 128  // 4 MB
	bwtRows    = 8    // places where undoing it starts
	bwtStep    = 4096 // divides a segment and a part
)

// bwtMemory is what decoding a block of n bytes needs: the rows, or a section and its model.
func bwtMemory(n uint64) uint64 { return 4*n + 130*seg }

func bwtPart(n int) int { return n / (bwtRows * bwtStep) * bwtStep }

// ---------- suffix array ----------

// symbol: the text of the first level are bytes, later numbers, the names of substrings.
type symbol interface{ byte | uint32 }

const noSuffix = math.MaxUint32

// suffixBuckets finds where the suffixes with a certain first character end or begin.
func suffixBuckets[T symbol](s []T, to []uint32, ends bool) {
	clear(to)
	for _, c := range s {
		to[c]++
	}
	sum := uint32(0)
	for i, k := range to {
		if !ends {
			to[i] = sum
		}
		sum += k
		if ends {
			to[i] = sum
		}
	}
}

// induceSuffixes sorts all suffixes, given the order of those that start a run
// of smaller ones. The suffix before another one is larger than that if its
// first character is, or if both are equal and the other one is larger than its
// own next.
func induceSuffixes[T symbol](s []T, sa, to []uint32) {
	n := len(s)
	suffixBuckets(s, to, false)
	last := s[n-1]
	sa[to[last]] = uint32(n - 1) // before all others: nothing follows
	to[last]++
	for i := range sa {
		j := int(sa[i]) - 1
		if j < 0 || j+1 >= n {
			continue
		}
		if c := s[j]; c >= s[j+1] {
			at := to[c]
			to[c] = at + 1
			sa[at] = uint32(j)
		}
	}
	suffixBuckets(s, to, true)
	for i := n - 1; i >= 0; i-- {
		j := int(sa[i]) - 1
		if j < 0 || j+1 >= n {
			continue
		}
		if c, next := s[j], s[j+1]; c < next || (c == next && i >= int(to[c])) {
			at := to[c] - 1
			to[c] = at
			sa[at] = uint32(j)
		}
	}
}

func fillSuffixes(sa []uint32) {
	for i := range sa {
		sa[i] = noSuffix
	}
}

func sortSuffixes[T symbol](s []T, sa []uint32, names int) {
	n := len(s)
	if n == 1 {
		sa[0] = 0
		return
	}
	small := make([]bool, n) // is the suffix smaller than the next one?
	for i := n - 2; i >= 0; i-- {
		small[i] = s[i] < s[i+1] || (s[i] == s[i+1] && small[i+1])
	}
	starts := func(i int) bool { return i > 0 && small[i] && !small[i-1] } // a smaller suffix after a larger one
	samePart := func(a, b int) bool {                                      // from one start to the next
		for d := 0; ; d++ {
			if a+d >= n || b+d >= n || s[a+d] != s[b+d] || small[a+d] != small[b+d] {
				return false
			}
			if d > 0 && (starts(a+d) || starts(b+d)) {
				return starts(a+d) && starts(b+d)
			}
		}
	}
	to := make([]uint32, names)
	// 1. sort the parts between two starts
	suffixBuckets(s, to, true)
	fillSuffixes(sa)
	for i := 1; i < n; i++ {
		if starts(i) {
			to[s[i]]--
			sa[to[s[i]]] = uint32(i)
		}
	}
	induceSuffixes(s, sa, to)
	// 2. number them; equal parts get the same number
	m, count := 0, 0
	for _, x := range sa {
		if starts(int(x)) {
			sa[m] = x
			m++
		}
	}
	fillSuffixes(sa[m:])
	for i := range m {
		if i == 0 || !samePart(int(sa[i-1]), int(sa[i])) {
			count++
		}
		sa[m+int(sa[i])/2] = uint32(count - 1) // two starts are never next to each other
	}
	part := sa[n-m:]
	for i, k := n-1, n; i >= m; i-- {
		if sa[i] != noSuffix {
			k--
			sa[k] = sa[i]
		}
	}
	// 3. the order of the starts, and with it that of everything
	if count < m {
		sortSuffixes(part, sa[:m:m], count)
	} else {
		for i, name := range part {
			sa[name] = uint32(i)
		}
	}
	for i, k := 1, 0; i < n; i++ {
		if starts(i) {
			part[k] = uint32(i)
			k++
		}
	}
	for i := range m {
		sa[i] = part[sa[i]]
	}
	fillSuffixes(sa[m:])
	suffixBuckets(s, to, true)
	for i := m - 1; i >= 0; i-- {
		j := sa[i]
		sa[i] = noSuffix
		c := s[j]
		to[c]--
		sa[to[c]] = j
	}
	induceSuffixes(s, sa, to)
}

// ---------- the model for the transformed text ----------

// bwtRun: most bytes repeat the last one. After three in a row, one decision
// says whether that goes on; otherwise, the bits of the byte are predicted by
// what came recently (order 0, learning fast), and by what follows the last byte
// and the last different one. A table corrects the result.
const bwtRun = 3

type bwtModel struct {
	recent      [256]uint16
	after       [256][256]uint16
	fix         [bwtRun + 1][2][256][17]uint16 // by run length, and whether the last byte is still possible
	run         uint16
	runByLength [32]uint16
	runByByte   [10][256]uint16
}

func bwtLearn(p *uint16, y int32, rate uint) { *p += uint16((y - int32(*p)) >> (rate & 15)) }
func bwtWithin(p uint32) uint32              { return min(max(p, 16), 65519) }

// bwtCode codes a section of a transformed block, with a model of its own.
func bwtCode(c *rc, s []byte) {
	m := &bwtModel{run: 50000}
	for i := range 256 {
		m.recent[i] = 32768
		for k := range 256 {
			m.after[i][k] = 32768
		}
	}
	for r := range m.fix {
		for h := range 2 {
			for i := range 256 {
				for k := range 17 {
					m.fix[r][h][i][k] = uint16(min(k<<12, 65535))
				}
			}
		}
	}
	for i := range m.runByLength {
		m.runByLength[i] = 50000
	}
	for i := range m.runByByte {
		for k := range 256 {
			m.runByByte[i][k] = 50000
		}
	}
	dec := c.mode == rcDec
	last, other, run := byte(0), byte(0), 0 // the last byte, the one before the run, its length
	for i := range s {
		v := byte(0)
		if !dec {
			v = s[i]
		}
		if run >= bwtRun {
			k, l := 28, 9
			switch {
			case run < 8:
				k, l = run, run
			case run < 16:
				k, l = run, 8
			case run < 32:
				k, l = 16+(run-16)/4, 8
			case run < 255:
				k = 20 + run/32
			}
			a, b := &m.runByLength[k], &m.runByByte[l][last]
			yes := 0
			if v == last {
				yes = 1
			}
			yes = c.bit(bwtWithin((5*uint32(*a)+6*uint32(*b)+5*uint32(m.run))>>4), yes)
			y := -int32(yes) & 65535
			bwtLearn(a, y, 7)
			bwtLearn(b, y, 5)
			bwtLearn(&m.run, y, 4)
			if yes != 0 {
				s[i] = last
				run++
				continue
			}
		}
		p1, p2, fix := &m.after[last], &m.after[other], &m.fix[min(run, bwtRun)]
		r, possible, expect := uint32(1), uint32(1), uint32(last)|256
		for b := 7; b >= 0; b-- {
			q := r & 255
			p := (7*uint32(m.recent[q]) + 7*uint32(p1[q]) + 2*uint32(p2[q])) >> 4
			f := &fix[possible&1][q]
			k := p >> 12 & 15
			x := int32(f[k]) + (int32(f[k+1])-int32(f[k]))*int32(p&4095)>>12
			bit := c.bit(bwtWithin((3*uint32(x)+p)>>2), int(v>>b&1))
			y := -int32(bit) & 65535
			bwtLearn(&m.recent[q], y, 2)
			bwtLearn(&p1[q], y, 4)
			bwtLearn(&f[k], y, 6)
			bwtLearn(&f[k+1], y, 6)
			r = r*2 + uint32(bit)
			possible = 0
			if r == expect>>b {
				possible = 1
			}
		}
		v = byte(r)
		s[i] = v
		if v == last {
			run++
		} else {
			other, last, run = last, v, 0
		}
	}
}

// ---------- blocks ----------

// bwtSort returns the transformed text, and the rows where the decoder starts.
// Rows of the sorted matrix: 0 is the empty suffix. The last column has no byte
// in the row of the whole text, so the result leaves that row out. row[k] is the
// one of the suffix at k * bwtPart(n).
func bwtSort(s []byte) (t []byte, row [bwtRows]uint32) {
	n, part := len(s), bwtPart(len(s))
	sa := make([]uint32, n)
	sortSuffixes(s, sa, 256)
	t = make([]byte, 1, n)
	t[0] = s[n-1]
	for i, x := range sa {
		at := int(x)
		if at > 0 {
			t = append(t, s[at-1])
		}
		if at%bwtStep == 0 {
			for k := range row {
				if at == k*part {
					row[k] = uint32(i + 1)
				}
			}
		}
	}
	return t, row
}

// bwtRestore undoes the sorting of the segments list of t, which hold n bytes, in place.
func bwtRestore(threads int, t []byte, list []uint32, n int, row *[bwtRows]uint32) {
	for _, r := range row {
		if r < 1 || uint64(r) > uint64(n) {
			corrupt()
		}
	}
	place := func(i int) []byte { return t[int(list[i])*seg:][:min(seg, n-i*seg)] }
	var first [257]uint32 // the rows that begin with a byte
	for i := range list {
		for _, b := range place(i) {
			first[int(b)+1]++
		}
	}
	first[0] = 1
	for b := range 256 {
		first[b+1] += first[b]
	}
	// the row of the suffix without its first byte. All entries stay within 0..n, whatever the data
	next := make([]uint32, n+1)
	to, r := first, uint32(0)
	for i := range list {
		for _, b := range place(i) {
			if r == row[0] {
				r++
			}
			next[to[b]] = r
			to[b]++
			r++
		}
	}
	shift := 0
	for n>>shift > 65535 {
		shift++
	}
	hint := make([]byte, n>>shift+1) // the byte that the first of some rows begins with
	for i, b := 0, 0; i < len(hint); i++ {
		for uint32(i<<shift) >= first[b+1] {
			b++
		}
		hint[i] = byte(b)
	}
	step := func(at *uint32, to *byte) {
		a := *at
		b := int(hint[a>>shift])
		for a >= first[b+1] {
			b++
		}
		*to = byte(b)
		*at = next[a]
	}
	// each thread does some of the parts, all of them at once
	part, tasks := bwtPart(n), 1
	for tasks*2 <= min(threads, bwtRows) {
		tasks *= 2
	}
	err := parallel(threads, tasks, func(task int) {
		count := bwtRows / tasks
		k0 := task * count
		at := *row
		var to [bwtRows][]byte
		for i := 0; i < part; i += bwtStep {
			for k := k0; k < k0+count; k++ {
				p := k*part + i
				to[k] = place(p / seg)[p%seg:][:bwtStep]
			}
			for j := range bwtStep {
				for k := k0; k < k0+count; k++ {
					step(&at[k], &to[k][j])
				}
			}
		}
		if task == tasks-1 { // the rest follows the last part
			for p := bwtRows * part; p < n; p++ {
				step(&at[bwtRows-1], &place(p / seg)[p%seg])
			}
		}
	})
	if err != nil {
		fail(err)
	}
}
