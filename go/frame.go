package scheat

// Frames: transformations, segments, parallel jobs, header.
// The format is described in docs/FORMAT.md.
// Counterpart of c/src/frame.c.

import (
	"encoding/binary"
	"sync"
)

const (
	formatVersion = 1
	flagArchive   = 1
	flagStored    = 2
	flagLayers    = 4       // has layers that versions before 1.2 do not know
	flagCode      = 8       // has layer 6 or segments of machine code: since 1.3
	flagText      = 16      // has sorted text, or a model that skips: since 1.5
	transMax      = 1 << 31 // transformed data of one frame
	sigGroup      = 1 << 20
	maxGroups     = 256
	maxLayers     = 8
	tabBitsMax    = 22
	memoryMax     = 65536 // MiB; far more than any valid frame needs
	headerMax     = 32
	frameMax      = 1 << 30
)

// codecs for general data
const (
	codecLZ = iota
	codecLite
	codecFull
	codecMax
	codecSkip // added to the three before it
)

// layers: reversible transformations applied to the whole frame before modelling
const (
	layerRecompress = 1 + iota
	layerBranch
	layerDedup
	layerSplit
	layerCopies
	layerARM64
)

type level struct {
	codec, effort, tabBits     int
	recompress, signals, dedup bool
	text                       bool // look for text that is better sorted
	group, maxGroups, frame    int
}

var levels = [10]level{
	//  codec     eff tab recomp signals dedup text  group    groups frame
	{codecLZ, 0, 0, false, false, false, false, 0, 1, 64 << 20},
	{codecLZ, 1, 0, false, false, true, false, 4 << 20, 64, 64 << 20},
	{codecLZ, 2, 0, true, false, true, false, 4 << 20, 64, 64 << 20},
	{codecLZ, 3, 0, true, true, true, false, 8 << 20, 64, 64 << 20},
	{codecLZ, 4, 0, true, true, true, false, 8 << 20, 64, 64 << 20},
	{codecLZ, 5, 0, true, true, true, false, 16 << 20, 64, 256 << 20},
	{codecSkip | codecLite, 0, 18, true, true, true, true, 1 << 19, 32, 256 << 20},
	{codecSkip | codecFull, 0, 18, true, true, true, false, 1 << 19, 32, 256 << 20},
	{codecSkip | codecFull, 0, 19, true, true, true, false, 4 << 20, 8, 256 << 20},
	{codecSkip | codecMax, 0, 20, true, true, true, false, 1 << 30, 1, 512 << 20},
}

// ---------- segment lists and groups ----------

// job is one group of segments of the same kind, coded as one stream.
type job struct {
	kind    int
	seg     []uint32
	bytes   int    // size of the segments
	data    []byte // the stream
	bytesIn int    // decoding: its size
	block   *block // of sorted text, whose jobs are the sections,
	at      int    // starting at this segment of the block
}

// block is a part of the sorted text that is sorted as a whole.
type block struct {
	seg    []uint32
	bytes  int
	sorted []byte
	row    [bwtRows]uint32
}
type plan struct {
	t                      []byte
	n, nseg                int // size of t, in bytes and in segments
	kind                   []uint8
	par                    []uint32
	codec, effort, tabBits int
	dec                    bool
	list                   [segKinds][]uint32
	bytes                  [segKinds]int
	groups                 [segKinds]int
	warm                   int // segments coded before the groups fork
	job                    []job
	block                  []*block
	modelBytes             int
	model                  *mix // after the warm-up, copied by every group
	mu                     sync.Mutex
	spare                  []*mix // models that finished groups no longer need
}

func (p *plan) segLen(i int) int { return min(seg, p.n-i*seg) }

func (p *plan) listSegments() {
	for i, k := range p.kind {
		p.list[k] = append(p.list[k], uint32(i))
		p.bytes[k] += p.segLen(i)
	}
}
func (p *plan) addJob(kind, i0, i1 int) {
	j := job{kind: kind, seg: p.list[kind][i0:i1]}
	for _, i := range j.seg {
		j.bytes += p.segLen(int(i))
	}
	p.job = append(p.job, j)
}

// makeJobs orders the work: warm-up, sorted text, signals, general groups. Everything but
// the general groups can start at once; it returns the number of those jobs.
func (p *plan) makeJobs() (first int) {
	if p.warm != 0 {
		p.addJob(segGen, 0, p.warm)
	}
	text := p.list[segText]
	for b, blocks := 0, p.groups[segText]; b < blocks; b++ {
		i0, i1 := len(text)*b/blocks, len(text)*(b+1)/blocks
		x, n := &block{seg: text[i0:i1]}, i1-i0
		sections := (n + bwtSection - 1) / bwtSection
		for i := range sections {
			p.addJob(segText, i0+n*i/sections, i0+n*(i+1)/sections)
			j := &p.job[len(p.job)-1]
			j.block, j.at = x, n*i/sections
			x.bytes += j.bytes
		}
		p.block = append(p.block, x)
	}
	for k := segRaw - 1; k >= segGen; k-- {
		w, G := 0, p.groups[k]
		if k == segGen {
			w = p.warm
			first = len(p.job)
		}
		m := uint64(len(p.list[k]) - w)
		for g := range uint64(G) {
			p.addJob(k, w+int(m*g/uint64(G)), w+int(m*(g+1)/uint64(G)))
		}
	}
	if G := p.groups[segGen]; G != 0 {
		p.modelBytes = sizeInt(uint64(p.warm+(len(p.list[segGen])-p.warm+G-1)/G) * seg)
	}
	return first
}

func (p *plan) gather(list []uint32, to []byte) {
	for i, x := range list {
		copy(to[i*seg:], p.t[int(x)*seg:][:p.segLen(int(x))])
	}
}
func (p *plan) scatter(list []uint32, from []byte) {
	for i, x := range list {
		copy(p.t[int(x)*seg:][:p.segLen(int(x))], from[i*seg:])
	}
}

// nextPar is the parameter of the segment that continues the same recording.
func nextPar(kind int, par uint32) uint32 {
	if kind != segMono && kind != segStereo {
		return par
	}
	frame := sigFrame(kind, par)
	return par&sigPhaseMask | (par>>sigPhaseShift+frame*seg-seg)%frame<<sigPhaseShift
}
func (p *plan) continues(a, b uint32) bool {
	return b == a+1 && p.par[b] == nextPar(int(p.kind[a]), p.par[a])
}

// stretch returns the end of the run of list items from i on that go on in the same way.
func (p *plan) stretch(list []uint32, i int) int {
	for i++; i < len(list) && p.continues(list[i-1], list[i]); i++ {
	}
	return i
}

// fork returns a copy of the warm model.
func (p *plan) fork() *mix {
	var m *mix
	p.mu.Lock()
	if n := len(p.spare); n > 0 {
		m, p.spare = p.spare[n-1], p.spare[:n-1]
	}
	p.mu.Unlock()
	if m == nil {
		m = &mix{}
	}
	m.copyFrom(p.model)
	return m
}
func (p *plan) release(m *mix) {
	p.mu.Lock()
	p.spare = append(p.spare, m)
	p.mu.Unlock()
}

func (p *plan) runJob(n int) {
	j := &p.job[n]
	var c *rc
	if p.dec {
		c = newDecoder(j.data)
	} else {
		c = newEncoder()
	}
	fork := p.warm != 0 && j.kind == segGen && n > 0
	pre := 0
	if fork {
		pre = p.warm * seg
	}
	s := make([]byte, pre+j.bytes)
	if fork {
		p.gather(p.list[segGen][:p.warm], s)
	}
	if !p.dec && j.kind != segText {
		p.gather(j.seg, s[pre:])
	}
	switch {
	case j.kind == segText:
		if !p.dec {
			copy(s, j.block.sorted[j.at*seg:])
		}
		if j.at == 0 {
			for i, r := range j.block.row {
				j.block.row[i] = c.bits(32, r)
			}
		}
		bwtCode(c, s)
	case j.kind == segGen && p.codec == codecLZ:
		if p.dec {
			lzDecode(c, s)
		} else {
			lzEncode(c, s, p.effort)
		}
	case j.kind == segGen:
		var m *mix
		if fork {
			m = p.fork()
		} else {
			m = newMix(p.modelBytes, p.codec&3-codecLite, p.tabBits, p.codec&codecSkip != 0)
		}
		for i, k := 0, 0; i < len(j.seg); i = k { // merge equal neighbours: pixel rows go on
			k = p.stretch(j.seg, i)
			m.code(c, s, pre+i*seg, min(pre+k*seg, len(s)), p.par[j.seg[i]])
		}
		if fork {
			p.release(m)
		} else if p.warm != 0 {
			p.model = m
		}
	default:
		g := &sig{}
		for i, k := 0, 0; i < len(j.seg); i = k {
			k = p.stretch(j.seg, i)
			g.code(c, s, i*seg, min(k*seg, len(s)), j.kind, p.par[j.seg[i]], false)
		}
	}
	if p.dec {
		p.scatter(j.seg, s[pre:])
	} else {
		c.finish()
		j.data = c.out
	}
}
func (p *plan) runJobs(threads, first int) {
	var err error
	if !p.dec {
		err = parallel(threads, len(p.block), func(i int) {
			x := p.block[i]
			s := make([]byte, x.bytes)
			p.gather(x.seg, s)
			x.sorted, x.row = bwtSort(s)
		})
	}
	if err == nil {
		err = parallel(threads, first, p.runJob)
	}
	for _, x := range p.block {
		x.sorted = nil
		if p.dec && err == nil {
			bwtRestore(threads, p.t, x.seg, x.bytes, &x.row)
		}
	}
	if err == nil {
		err = parallel(threads, len(p.job)-first, func(i int) { p.runJob(first + i) })
	}
	p.model, p.spare = nil, nil
	if err != nil {
		fail(err)
	}
}

// ---------- header ----------

type header struct {
	level, flags          int
	content, body, memory uint64
	size                  int
}

func (h *header) put(o *buf) {
	at := len(o.b)
	o.put([]byte("SCHT"))
	o.u8(formatVersion<<4 | byte(h.level))
	o.u8(byte(h.flags))
	o.varint(h.content)
	o.varint(h.body)
	o.varint(h.memory)
	o.b = binary.LittleEndian.AppendUint16(o.b, uint16(xxh64(o.b[at:])))
}

// getHeader reads the header at b. ErrTruncated: more bytes are needed.
func getHeader(b []byte) (h header, err error) {
	if n := min(len(b), 4); string(b[:n]) != "SCHT"[:n] {
		return h, ErrFormat
	}
	if len(b) < 6 {
		return h, ErrTruncated
	}
	if b[4]>>4 != formatVersion {
		return h, ErrVersion
	}
	h.level, h.flags = int(b[4]&15), int(b[5])
	p := 6
	for _, v := range [3]*uint64{&h.content, &h.body, &h.memory} {
		for s := 0; ; s += 7 {
			if p >= len(b) {
				return h, ErrTruncated
			}
			if s > 42 {
				return h, ErrCorrupt
			}
			*v |= uint64(b[p]&127) << s
			p++
			if b[p-1] < 128 {
				break
			}
		}
	}
	if p+2 > len(b) {
		return h, ErrTruncated
	}
	if uint16(le16(b[p:])) != uint16(xxh64(b[:p])) {
		return h, ErrCorrupt
	}
	if h.flags&^(flagArchive|flagStored|flagLayers|flagCode|flagText) != 0 { // features we do not know
		return h, ErrVersion
	}
	if h.level > 9 || h.content > frameMax || h.memory > memoryMax || h.body < 8 {
		return h, ErrCorrupt
	}
	h.size = p + 2
	return h, nil
}

// ---------- compression ----------

func storeFrame(src []byte, lev, flags int) []byte {
	o := buf{b: make([]byte, 0, len(src)+headerMax+8)}
	h := header{level: lev, flags: flags | flagStored, content: uint64(len(src)), body: uint64(len(src)) + 8}
	h.put(&o)
	o.put(src)
	o.le64(xxh64(src))
	return o.b
}

type layer struct {
	id   int
	org  int // size of the data before the layer
	side []byte
}

// layerMemory is what layer i needs while it is undone: its data and, unless
// that is the content, its result. n: size of the data after all layers.
func layerMemory(l []layer, i, n int) uint64 {
	m := uint64(n)
	if i+1 < len(l) {
		m = uint64(l[i+1].org)
	}
	if i > 0 && l[i].id != layerBranch {
		m += uint64(l[i].org)
	}
	return m
}

// memory is the memory figure of the header, in bytes: the content plus the
// larger of the two stages of decoding (coding the segments; undoing the
// layers). scratch: extra memory for rebuilding the most demanding stream.
func (p *plan) memory(content uint64, l []layer, scratch uint64) uint64 {
	m, coding, stage := uint64(0), uint64(0), uint64(0)
	if len(l) > 0 {
		m = uint64(p.n)
	}
	if G := p.groups[segGen]; G != 0 {
		model := uint64(lzMemory)
		if p.codec != codecLZ {
			model = mixMemory(uint64(p.modelBytes), p.codec&3-codecLite, p.tabBits, p.codec&codecSkip != 0)
		}
		if p.warm != 0 {
			model *= 2
		}
		coding = uint64(p.bytes[segGen]/G) + model
	}
	if B := p.groups[segText]; B != 0 {
		coding = max(coding, bwtMemory(uint64(p.bytes[segText]/B+seg)))
	}
	m += coding
	for i := range l {
		stage = max(stage, layerMemory(l, i, p.n))
	}
	return content + max(m, stage+scratch)
}
func roundMiB(n uint64) uint64 { return (n + 1<<20 - 1) >> 20 }

// compressFrame makes one frame. It never modifies src.
// groupCount is the number of groups for that many bytes of general data.
func groupCount(L *level, bytes int) int {
	G := min(bytes/L.group, L.maxGroups)
	if L.codec != codecLZ && G > 4 { // 8 MB each; a multiple of 4 keeps 2 or 4 threads busy to the end
		G = min(G, max(bytes>>23&^3, 4))
	}
	return max(G, 1)
}

func compressFrame(src []byte, o *settings, flags int) []byte {
	L, n, threads := &levels[o.level], len(src), o.threads
	if o.level == 0 || n < 16 {
		return storeFrame(src, o.level, flags)
	}

	// 1. transformations
	var layers []layer
	var h hints
	cur := src
	scratch := uint64(0)
	fresh := []span{{0, n}}
	// the decoder refuses anything larger
	limit := min(transMax, uint64(n)*64+64<<20+seg)
	if L.recompress && !o.noRecompress {
		for depth := 0; depth < 3 && uint64(len(cur)) < limit; depth++ {
			t, side, ok := recompressForward(threads, cur, int(min(1<<30, limit-uint64(len(cur)))), &h, &fresh, &scratch)
			if !ok {
				break
			}
			layers = append(layers, layer{layerRecompress, len(cur), side.b})
			cur = t.b
		}
	}
	if L.signals {
		h.scan(cur)
		h.sort()
	}
	for _, x := range []struct {
		id      int
		forward func(int, []byte, *buf, *buf, *hints) bool
	}{{layerARM64, arm64Forward}, {layerSplit, splitForward}} { // machine code
		var t, side buf
		if x.forward(threads, cur, &t, &side, &h) {
			layers = append(layers, layer{x.id, len(cur), side.b})
			cur = t.b
		}
	}
	if L.dedup {
		var t, side buf
		if id := dedupForward(cur, groupCount(L, len(cur)), &t, &side, &h); id != 0 {
			layers = append(layers, layer{id, len(cur), side.b})
			cur = t.b
		}
	}

	// 2. how is each segment modelled?
	p := &plan{t: cur, n: len(cur), nseg: (len(cur) + seg - 1) / seg, codec: L.codec, effort: L.effort, tabBits: L.tabBits}
	p.kind, p.par = make([]uint8, p.nseg), make([]uint32, p.nseg)
	A := &analysis{s: cur, nseg: p.nseg, kind: p.kind, par: p.par, hints: &h, mixing: L.codec != codecLZ, signals: L.signals}
	A.run(threads)
	if L.text {
		A.findText(threads, L.codec&3-codecLite, L.tabBits)
	}
	p.listSegments()

	// 3. groups that can be coded in parallel
	cnt, size, textFlag := len(p.list[segGen]), p.bytes[segGen], 0
	G := groupCount(L, size)
	if cnt != 0 {
		p.groups[segGen] = G
	}
	if L.codec != codecLZ && G > 1 { // learn once, then fork: a twelfth of the data, 256 KB to 2 MB
		p.warm = min(max(cnt/12, 8), 64)
		if p.warm+G > cnt {
			p.warm, p.groups[segGen] = 0, 1
		}
	}
	for k := segMono; k < segRaw; k++ {
		if len(p.list[k]) != 0 {
			p.groups[k] = max(min(p.bytes[k]/sigGroup, maxGroups), 1)
		}
	}
	p.groups[segText] = (len(p.list[segText]) + bwtBlock - 1) / bwtBlock
	if len(p.list[segText]) != 0 || cnt != 0 && p.codec&codecSkip != 0 {
		textFlag = flagText
	}
	p.runJobs(threads, p.makeJobs())

	// 4. write it all down
	var b buf
	b.varint(uint64(len(layers)))
	for _, l := range layers {
		b.u8(byte(l.id))
		b.varint(uint64(l.org))
		b.varint(uint64(len(l.side)))
	}
	b.varint(uint64(len(cur)))
	for i, k := 0, 0; i < p.nseg; i = k { // runs of segments: kind, count, parameter
		for k = i + 1; k < p.nseg && p.kind[k] == p.kind[i] && p.continues(uint32(k-1), uint32(k)); k++ {
		}
		b.varint(uint64(k-i-1)<<3 | uint64(p.kind[i]))
		if p.kind[i] < segRaw {
			b.varint(uint64(p.par[i]))
		}
	}
	if cnt != 0 {
		b.u8(byte(p.codec<<5 | p.tabBits))
		b.varint(uint64(p.warm))
	}
	for k := range segKinds {
		if k != segRaw && len(p.list[k]) != 0 {
			b.varint(uint64(p.groups[k]))
		}
	}
	for i := range p.job {
		b.varint(uint64(len(p.job[i].data)))
	}
	total := uint64(len(b.b)) + uint64(p.bytes[segRaw]) + 8
	for _, l := range layers {
		total += uint64(len(l.side))
	}
	for i := range p.job {
		total += uint64(len(p.job[i].data))
	}
	if total >= uint64(n)+8 {
		return storeFrame(src, o.level, flags)
	}
	for _, l := range layers {
		if l.id == layerARM64 {
			flags |= flagCode
		} else if l.id >= layerSplit {
			flags |= flagLayers
		}
	}
	for i, k := range p.kind {
		if k == segGen && p.par[i] >= parCode {
			flags |= flagCode
		}
	}
	hd := header{level: o.level, flags: flags | textFlag, content: uint64(n), body: total, memory: roundMiB(p.memory(uint64(n), layers, scratch))}
	out := buf{b: make([]byte, 0, int(total)+headerMax)}
	hd.put(&out)
	out.put(b.b)
	for _, l := range layers {
		out.put(l.side)
	}
	for i := range p.job {
		out.put(p.job[i].data)
	}
	for _, i := range p.list[segRaw] {
		out.put(cur[int(i)*seg:][:p.segLen(int(i))])
	}
	out.le64(xxh64(src))
	return out.b
}

// ---------- decompression ----------

// decompressFrame decodes the body b of a frame with the header h. dst is
// called once, as late as possible, to get the memory for the content.
func decompressFrame(b []byte, h *header, threads int, dst func() []byte) {
	body, content := b[:len(b)-8], h.content // the checksum follows
	r := rd{b: body}
	if h.flags&flagStored != 0 {
		if uint64(len(body)) != content {
			corrupt()
		}
		copy(dst(), body)
		return
	}
	nl := r.varint()
	if nl > maxLayers {
		corrupt()
	}
	layers := make([]layer, nl)
	sizes := make([]int, nl)
	limit := content*64 + 64<<20 + seg
	for i := range layers {
		id, org, sn := int(r.u8()), r.varint(), r.varint()
		need := 0
		if id == layerARM64 {
			need = flagCode
		} else if id > layerDedup {
			need = flagLayers
		}
		if id < layerRecompress || id > layerARM64 || h.flags&need != need || org > transMax || org > limit || sn > uint64(len(b)) || (i == 0 && org != content) {
			corrupt()
		}
		layers[i], sizes[i] = layer{id: id, org: sizeInt(org)}, int(sn)
	}
	tn := r.varint()
	if tn > transMax || tn > limit || (nl == 0 && tn != content) {
		corrupt()
	}

	n := sizeInt(tn)
	p := &plan{dec: true, n: n, nseg: (n + seg - 1) / seg}
	p.kind, p.par = make([]uint8, 0, p.nseg), make([]uint32, 0, p.nseg)
	for len(p.kind) < p.nseg {
		v := r.varint()
		kind, cnt, par := int(v&7), v>>3+1, uint64(0)
		if kind >= segKinds || cnt > uint64(p.nseg-len(p.kind)) || kind == segText && h.flags&flagText == 0 {
			corrupt()
		}
		if kind < segRaw {
			par = r.varint()
			if par>>32 != 0 {
				corrupt()
			}
			if kind == segGen {
				if code := par >= parCode; code && (h.flags&flagCode == 0 || par >= parCode+8 || par&6 == 2) || !code && par>>14 != 0 && par&16383 < 32 {
					corrupt()
				}
			} else if !sigParOK(kind, uint32(par)) {
				corrupt()
			}
		}
		for x := uint32(par); cnt > 0; cnt-- {
			p.kind = append(p.kind, uint8(kind))
			p.par = append(p.par, x)
			x = nextPar(kind, x)
		}
	}
	p.listSegments()
	if cnt := len(p.list[segGen]); cnt != 0 {
		v, w := int(r.u8()), r.varint()
		p.codec, p.tabBits = v>>5, v&31
		if p.codec == codecSkip || p.codec > codecSkip && h.flags&flagText == 0 || p.tabBits > tabBitsMax || w > uint64(cnt) {
			corrupt()
		}
		if p.codec == codecLZ && w != 0 || p.codec != codecLZ && p.tabBits < 10 {
			corrupt()
		}
		p.warm = int(w)
	}
	for k := range segKinds {
		if k == segRaw {
			continue
		}
		if cnt := len(p.list[k]); cnt != 0 {
			g, w := r.varint(), 0
			if k == segGen {
				w = p.warm
			}
			if g == 0 || g > maxGroups || int(g)+w > cnt || k == segText && cnt > int(g)*bwtBlock {
				corrupt()
			}
			p.groups[k] = int(g)
		}
	}
	first := p.makeJobs()
	// the header must not understate the memory: callers rely on it for their limit
	if roundMiB(p.memory(content, layers, 0)) > h.memory {
		corrupt()
	}
	for i := range p.job {
		l := r.varint()
		if l > uint64(len(b)) {
			corrupt()
		}
		p.job[i].bytesIn = int(l)
	}
	for i := range layers {
		layers[i].side = r.bytes(sizes[i])
	}
	for i := range p.job {
		p.job[i].data = r.bytes(p.job[i].bytesIn)
	}
	if p.bytes[segRaw] != len(r.b)-r.pos {
		corrupt()
	}
	if nl == 0 {
		p.t = dst()
	} else {
		p.t = make([]byte, n)
	}
	for _, i := range p.list[segRaw] {
		l := p.segLen(int(i))
		copy(p.t[int(i)*seg:], r.bytes(l))
	}
	p.runJobs(threads, first)

	t := p.t
	for i := len(layers) - 1; i >= 0; i-- {
		l := &layers[i]
		if l.id == layerBranch {
			if l.org != len(t) {
				corrupt()
			}
			branchInverse(t, l.side)
			if i == 0 {
				copy(dst(), t)
			}
			continue
		}
		var o []byte
		if i == 0 {
			o = dst()
		} else {
			o = make([]byte, l.org)
		}
		switch l.id {
		case layerDedup, layerCopies:
			dedupInverse(l.id, t, l.side, o)
		case layerSplit:
			splitInverse(t, l.side, o)
		case layerARM64:
			arm64Inverse(t, l.side, o)
		default:
			// not negative: the memory figure was checked above
			recompressInverse(threads, t, l.side, o, h.memory<<20-content-layerMemory(layers, i, n))
		}
		t = o
	}
}
