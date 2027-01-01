package scheat

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"math/rand/v2"
	"os"
	"runtime"
	"runtime/debug"
	"sort"
	"sync/atomic"
	"testing"
	"testing/iotest"
)

// Damaged data has to be refused by explicit checks, and a recompression layer
// that cannot be undone is a bug even though no data is lost. Both safety nets
// report here.
var netUsed atomic.Int64

func TestMain(m *testing.M) {
	onInternalError = func(err runtime.Error) {
		if netUsed.Add(1) <= 3 {
			fmt.Printf("internal error: %v\n%s\n", err, debug.Stack())
		}
	}
	onLayerDropped = func() {
		if netUsed.Add(1) <= 3 {
			fmt.Println("a recompression layer could not be undone")
		}
	}
	code := m.Run()
	if n := netUsed.Load(); n != 0 && code == 0 {
		fmt.Printf("FAIL: %d internal errors or dropped layers, see above\n", n)
		code = 1
	}
	os.Exit(code)
}

func newRand() *rand.Rand { return rand.New(rand.NewPCG(20260101, 7)) }

func roundtrip(t *testing.T, src []byte, opts *Options, what string) []byte {
	t.Helper()
	c, err := Compress(src, opts)
	if err != nil {
		t.Fatalf("%s: compress: %v", what, err)
	}
	if len(c) > CompressBound(len(src)) {
		t.Errorf("%s: %d bytes exceed the bound", what, len(c))
	}
	d, err := Decompress(c, nil)
	if err != nil {
		t.Fatalf("%s: decompress: %v", what, err)
	}
	if !bytes.Equal(d, src) {
		t.Fatalf("%s: content differs", what)
	}
	return c
}

func TestAPI(t *testing.T) {
	msg := []byte("The quick brown fox jumps over the lazy dog. The quick brown fox jumps over the lazy dog again.")
	c := roundtrip(t, msg, nil, "message")
	if d := roundtrip(t, msg, &Options{Level: DefaultLevel}, "message"); !bytes.Equal(c, d) {
		t.Error("nil options are not the default level")
	}
	if d := roundtrip(t, msg, &Options{Threads: 2}, "message"); !bytes.Equal(c, d) {
		t.Error("the zero Level is not the default level")
	}
	info, err := Info(c)
	if err != nil || info.ContentSize != int64(len(msg)) || info.FrameSize != int64(len(c)) || info.Level != DefaultLevel || info.Archive {
		t.Errorf("info: %+v, %v", info, err)
	}
	for k := range 6 {
		if _, err := Info(c[:k]); !errors.Is(err, ErrTruncated) || !errors.Is(err, io.ErrUnexpectedEOF) {
			t.Errorf("info with %d bytes: %v", k, err)
		}
	}
	if _, err := Info([]byte("PK\x03\x04abcdefgh")); !errors.Is(err, ErrFormat) {
		t.Errorf("foreign data: %v", err)
	}
	if _, err := Decompress(msg, nil); !errors.Is(err, ErrFormat) {
		t.Errorf("foreign data: %v", err)
	}
	if _, err := Decompress(nil, nil); !errors.Is(err, ErrTruncated) {
		t.Errorf("no data: %v", err)
	}
	for _, o := range []Options{{Level: 10}, {Level: -2}, {FrameSize: -1}, {FrameSize: MaxFrameSize + 1}} {
		if _, err := Compress(msg, &o); !errors.Is(err, ErrOption) {
			t.Errorf("%+v: %v", o, err)
		}
		if _, err := NewWriter(io.Discard, &o); !errors.Is(err, ErrOption) {
			t.Errorf("%+v: %v", o, err)
		}
	}
	stored := roundtrip(t, msg, &Options{Level: NoCompression}, "stored")
	if info, err := Info(stored); err != nil || info.Level != 0 || !bytes.Contains(stored, msg) {
		t.Errorf("stored: %+v, %v", info, err)
	}
	roundtrip(t, nil, nil, "empty")
	v := bytes.Clone(c)
	v[4] += 0x10
	if _, err := Info(v); !errors.Is(err, ErrVersion) {
		t.Errorf("newer version: %v", err)
	}
	v = bytes.Clone(c)
	v[len(v)-1] ^= 1
	if _, err := Decompress(v, nil); !errors.Is(err, ErrChecksum) {
		t.Errorf("wrong checksum: %v", err)
	}
	if d, err := Decompress(append(bytes.Clone(c), stored...), nil); err != nil || !bytes.Equal(d, append(bytes.Clone(msg), msg...)) {
		t.Errorf("two frames: %v", err)
	}
	// the flag set by the command line tool for archives
	s, _ := (&Options{}).settings()
	a := compressFrame(msg, s, flagArchive)
	if info, err := Info(a); err != nil || !info.Archive {
		t.Errorf("archive flag: %+v, %v", info, err)
	}
}

func TestRoundtripSamples(t *testing.T) {
	last := ""
	for _, v := range vectors(t) {
		if v.name == last {
			continue
		}
		last = v.name
		src := sample(t, v.name)
		saved := bytes.Clone(src)
		// the other levels are part of TestVectors
		roundtrip(t, src, &Options{Level: 8}, v.name+", level 8")
		roundtrip(t, src, &Options{Level: 4, NoRecompress: true}, v.name+", without recompression")
		if !bytes.Equal(src, saved) {
			t.Fatalf("%s: the input was modified", v.name)
		}
	}
}

// Sizes around the segment and header boundaries, several kinds of content.
func TestRoundtripSynthetic(t *testing.T) {
	sizes := []int{0, 1, 2, 3, 7, 15, 16, 17, 100, 4095, 32767, 32768, 32769, 65535, 65537, 98305, 131071, 300001}
	if testing.Short() {
		sizes = sizes[:13]
	}
	r := newRand()
	for kind := range 5 {
		b := make([]byte, 300001)
		for i := range b {
			switch kind {
			case 0:
				b[i] = byte(r.Uint32())
			case 2:
				b[i] = "abcabd  \n"[r.IntN(9)]
			case 3:
				b[i] = 1
				if i&1 == 0 {
					b[i] = byte(i >> 3)
				}
				b[i] += byte(r.IntN(3))
			case 4:
				b[i] = byte(i % 251)
			}
		}
		for _, n := range sizes {
			for _, l := range []int{1, 3, 5, 6 + n&1} {
				roundtrip(t, b[:n], &Options{Level: l}, fmt.Sprintf("kind %d, %d bytes, level %d", kind, n, l))
			}
		}
	}
}

// A file inside a file inside a file, and more of it than the decoder accepts.
func TestNested(t *testing.T) {
	if testing.Short() {
		t.Skip("needs a lot of memory")
	}
	src := load(t, "extra", "nested.gz")
	roundtrip(t, src, &Options{Level: 2, Threads: 2}, "nested.gz")
}

// Archives of earlier versions must stay readable.
func TestOldArchives(t *testing.T) {
	for _, v := range []struct{ name, level string }{{"program.exe", "3"}, {"program.exe", "7"}, {"mixed.bin", "7"}, {"arm64.elf", "3"}, {"machine.bin", "7"}, {"copies.gz", "7"}, {"mixed.bin", "6"}, {"opcodes.bin", "9"}, {"tables.bin", "7"}, {"photo.bmp", "6"}} {
		out, err := Decompress(load(t, "old", v.name+"."+v.level+".scheat"), nil)
		if err != nil || !bytes.Equal(out, load(t, "samples", v.name)) {
			t.Errorf("%s, level %s: %v", v.name, v.level, err)
		}
	}
}

// Small blocks of sorted text, damaged, too.
func TestSortedText(t *testing.T) {
	text := load(t, "samples", "english.txt")
	r := newRand()
	for name, want := range map[string][]byte{"sorted.scheat": text, "sorted_small.scheat": text[:20001]} {
		packed := load(t, "extra", name)
		for _, n := range []int{1, 2, 8} {
			if out, err := Decompress(packed, &DecompressOptions{Threads: n}); err != nil || !bytes.Equal(out, want) {
				t.Errorf("%s, %d threads: %v", name, n, err)
			}
		}
		for range 200 {
			d := bytes.Clone(packed)
			d[20+r.IntN(len(d)-20)] ^= 1 << r.IntN(8)
			if out, err := Decompress(d, nil); err == nil && !bytes.Equal(out, want) {
				t.Errorf("%s: damaged data gave a wrong result", name)
			}
		}
	}
	// blocks of all kinds, and the order of the suffixes compared with the slow way
	for _, n := range []int{1, 2, 3, 10, 1000, 2999, 40000, 150001} {
		for kind := range 5 {
			s := make([]byte, n)
			for i := range s {
				switch kind {
				case 0:
					s[i] = 7
				case 1:
					s[i] = byte(i % 3)
				case 2:
					s[i] = byte(r.IntN(2))
				case 3:
					s[i] = byte(r.Uint32())
				default:
					s[i] = "abracadabra, simsalabim"[i%23] ^ byte(b2i(r.IntN(40) == 0))
				}
			}
			sorted, row := bwtSort(s)
			if n < 3000 {
				all := make([]int, n+1)
				for i := range all {
					all[i] = i
				}
				sort.Slice(all, func(a, b int) bool { return bytes.Compare(s[all[a]:], s[all[b]:]) < 0 })
				k := 0
				for _, i := range all {
					if i > 0 {
						if sorted[k] != s[i-1] {
							t.Fatalf("%d bytes, kind %d: not sorted", n, kind)
						}
						k++
					}
				}
			}
			c := newEncoder()
			bwtCode(c, sorted)
			c.finish()
			list := make([]uint32, (n+seg-1)/seg)
			for i := range list {
				list[i] = uint32(i)
			}
			for _, threads := range []int{1, 3, 8} {
				u := make([]byte, n)
				bwtCode(newDecoder(c.out), u)
				if !bytes.Equal(u, sorted) {
					t.Fatalf("%d bytes, kind %d: wrong", n, kind)
				}
				bwtRestore(threads, u, list, n, &row)
				if !bytes.Equal(u, s) {
					t.Fatalf("%d bytes, kind %d, %d threads: not restored", n, kind, threads)
				}
			}
		}
	}
}

// Damaged archives must be refused - never crash, hang or return wrong data.
func TestDamage(t *testing.T) {
	names := []string{"office.zip", "document.pdf", "mixed.bin", "photo_prog.jpg", "chart.gif", "stereo24.wav", "program.exe", "mail.eml", "extreme.jpg", "photo_rgba.png", "machine.bin", "opcodes.bin", "arm64.bin", "copies.gz"}
	if testing.Short() {
		names = names[3:6]
	}
	r := newRand()
	for _, name := range names {
		rounds := 25
		src := load(t, "samples", name)
		for l := 1; l <= 7; l += 3 {
			c, err := Compress(src, &Options{Level: l})
			if err != nil {
				t.Fatal(err)
			}
			opts := &DecompressOptions{Threads: 2, MaxOutput: uint64(len(src))*4 + 1000}
			if l == 7 { // slow, and the layers are the same
				rounds = min(rounds, 10)
			}
			if name == "copies.gz" { // expands a lot
				rounds = 5
			}
			for k := range rounds {
				d := bytes.Clone(c)
				if k%5 == 0 {
					d = d[:r.IntN(len(d))]
				} else {
					within := len(d)
					if k%2 != 0 {
						within = min(within, 300)
					}
					for range k%3 + 1 {
						d[r.IntN(within)] ^= 1 << r.IntN(8)
					}
				}
				out, err := Decompress(d, opts)
				if bytes.Equal(d, c) {
					if err != nil {
						t.Errorf("%s, level %d: good data refused: %v", name, l, err)
					}
				} else if err == nil && !bytes.Equal(out, src) {
					t.Errorf("%s, level %d: damaged data gave a wrong result", name, l)
				}
			}
		}
	}
	// crafted: 5 KB whose PNG would be rebuilt into a gigabyte although the frame holds 60 MB,
	// and streams that cost far more time than their size suggests
	for _, name := range []string{"oversized.scheat", "slow_gif.scheat", "slow_jpeg.scheat"} {
		for _, n := range []int{1, 4} {
			if _, err := Decompress(load(t, "extra", name), &DecompressOptions{Threads: n}); !errors.Is(err, ErrCorrupt) {
				t.Errorf("%s, %d threads: %v", name, n, err)
			}
		}
	}
	// arbitrary garbage behind a valid start
	for range 3000 {
		g := make([]byte, 400)
		for i := range g {
			g[i] = byte(r.Uint32())
		}
		copy(g, "SCHT\x17")
		g[5] = byte(r.Uint32() & 31)
		if _, err := Decompress(g, &DecompressOptions{Threads: 1, MaxOutput: 1 << 20}); err == nil {
			t.Error("garbage accepted")
		}
	}
}

// The side information of layer 5 is short: hit it, not the data.
func TestDamagedCopies(t *testing.T) {
	c := load(t, "extra", "copies.scheat")
	src, err := Decompress(c, nil)
	if err != nil {
		t.Fatal(err)
	}
	r := newRand()
	for range 300 {
		at, bit := r.IntN(900), byte(1)<<r.IntN(8)
		c[at] ^= bit
		if out, err := Decompress(c, nil); err == nil && !bytes.Equal(out, src) {
			t.Error("damaged data gave a wrong result")
		}
		c[at] ^= bit
	}
}

// Damage behind the checksum of the header: the content of the frame is
// changed and the checksums are recomputed, so that the decoder has to cope.
func TestDamagedBody(t *testing.T) {
	names := []string{"office.zip", "photo.png", "photo_prog.jpg", "extreme.jpg", "chart.gif", "mail.eml", "program.exe", "machine.bin", "opcodes.bin", "arm64.bin", "mixed.bin", "stereo16.wav", "photo.bmp"}
	if testing.Short() {
		names = names[1:5]
	}
	r := newRand()
	for _, name := range names {
		src := load(t, "samples", name)
		for _, x := range [][2]int{{2, 40}, {3, 20}, {7, 8}} {
			l, rounds := x[0], x[1]
			c, err := Compress(src, &Options{Level: l})
			if err != nil {
				t.Fatal(err)
			}
			h, err := getHeader(c)
			if err != nil {
				t.Fatal(err)
			}
			for k := range rounds {
				body := bytes.Clone(c[h.size:])
				within := len(body) - 8
				if k%3 != 0 {
					within = min(within, 40<<(k%4*2))
				}
				for range 1 + k%2 {
					body[r.IntN(within)] ^= 1 << r.IntN(8)
				}
				out, err := appendFrame(nil, &h, body, 1)
				if err == nil && !bytes.Equal(out, src) {
					t.Errorf("%s, level %d: damaged data gave a wrong result", name, l)
				}
			}
		}
	}
}

func TestLimits(t *testing.T) {
	src := load(t, "samples", "english.txt")
	c, err := Compress(src, &Options{Level: 7})
	if err != nil {
		t.Fatal(err)
	}
	for _, x := range []struct {
		o    DecompressOptions
		want error
	}{
		{DecompressOptions{MaxOutput: uint64(len(src)) - 1}, ErrLimit},
		{DecompressOptions{MaxOutput: uint64(len(src)), MaxMemory: 1 << 20}, ErrLimit},
		{DecompressOptions{MaxOutput: uint64(len(src)), MaxMemory: 1 << 30}, nil},
	} {
		if _, err := Decompress(c, &x.o); !errors.Is(err, x.want) {
			t.Errorf("%+v: %v", x.o, err)
		}
		z, _ := NewReader(bytes.NewReader(c), &x.o)
		if _, err := io.Copy(io.Discard, z); !errors.Is(err, x.want) {
			t.Errorf("%+v: reader: %v", x.o, err)
		}
	}
	h, _ := getHeader(c)
	// an understated or absurd memory figure must be refused
	for _, m := range []uint64{0, h.memory - 1, memoryMax + 1, 1 << 44} {
		x := h
		x.memory = m
		var b buf
		x.put(&b)
		b.put(c[h.size:])
		if _, err := Decompress(b.b, &DecompressOptions{MaxMemory: 1 << 30}); !errors.Is(err, ErrCorrupt) {
			t.Errorf("memory %d: %v", m, err)
		}
	}
	// small frames
	m := load(t, "samples", "mixed.bin")
	f := roundtrip(t, m, &Options{Level: 7, FrameSize: 65536}, "64 KB frames")
	info, err := Info(f)
	if err != nil || info.ContentSize != 65536 {
		t.Errorf("small frames: %+v, %v", info, err)
	}
}

// Bombs: a few bytes that ask for a lot must not allocate it.
func TestClaims(t *testing.T) {
	frame := func(content uint64, body []byte) []byte {
		h := header{level: 7, content: content, body: uint64(len(body)) + 8, memory: memoryMax}
		var b buf
		h.put(&b)
		b.put(body)
		b.le64(0)
		return b.b
	}
	var before, after runtime.MemStats
	runtime.ReadMemStats(&before)
	var many []byte
	for range 1000 {
		many = append(many, frame(frameMax, []byte{0})...)
	}
	if _, err := Decompress(many, nil); err == nil {
		t.Error("accepted")
	}
	z, _ := NewReader(bytes.NewReader(many), nil)
	if _, err := z.Read(make([]byte, 1)); err == nil {
		t.Error("accepted")
	}
	// a body that is said to be huge, but never arrives
	h := header{content: 5, body: 1 << 48}
	var b buf
	h.put(&b)
	if _, err := Decompress(b.b, nil); !errors.Is(err, ErrTruncated) {
		t.Error(err)
	}
	z, _ = NewReader(bytes.NewReader(b.b), nil)
	if _, err := z.Read(make([]byte, 1)); !errors.Is(err, ErrTruncated) {
		t.Error(err)
	}
	runtime.ReadMemStats(&after)
	if n := after.TotalAlloc - before.TotalAlloc; n > 300<<20 {
		t.Errorf("%d MiB allocated", n>>20)
	}
}

func TestThreads(t *testing.T) {
	b := load(t, "samples", "mixed.bin")
	// repeat with changes, so that there are several groups of every kind
	n := len(b) * 8
	if testing.Short() {
		n = len(b) * 6
	}
	s := make([]byte, n)
	for i := range s {
		s[i] = b[i%len(b)]
		if i%1021 == 0 {
			s[i] ^= byte(i >> 9)
		}
	}
	many := []int{3, 8}
	if testing.Short() {
		many = many[:1]
	}
	for _, l := range []int{3, 7} {
		one, err := Compress(s, &Options{Level: l, Threads: 1})
		if err != nil {
			t.Fatal(err)
		}
		for _, n := range many {
			c, err := Compress(s, &Options{Level: l, Threads: n})
			if err != nil || !bytes.Equal(c, one) {
				t.Errorf("level %d: %d threads change the result (%v)", l, n, err)
			}
		}
		for _, n := range []int{4, 1}[:len(many)] {
			d, err := Decompress(one, &DecompressOptions{Threads: n})
			if err != nil || !bytes.Equal(d, s) {
				t.Errorf("level %d with %d threads: %v", l, n, err)
			}
		}
	}
}

// Streams are rebuilt in place by one thread, and separately by several.
func TestBatches(t *testing.T) {
	initTables()
	var src []byte
	for i, name := range []string{"photo.png", "office.zip", "photo_prog.jpg", "chart.gif", "text.txt.gz", "mail.eml"} {
		b := load(t, "samples", name)
		for k := range 24 >> i {
			src = append(append(src, b...), byte(k), byte(i))
		}
	}
	var h hints
	scratch := uint64(0)
	fresh := []span{{0, len(src)}}
	out, side, ok := recompressForward(3, src, 1<<30, &h, &fresh, &scratch)
	if !ok {
		t.Fatal("nothing found")
	}
	r := rd{b: side.b}
	r.varint()
	if n := r.varint(); n < 2 {
		t.Fatalf("only %d batches", n)
	}
	for _, threads := range []int{1, 3} {
		got := make([]byte, len(src))
		if err := protect(func() { recompressInverse(threads, out.b, side.b, got, scratch) }); err != nil || !bytes.Equal(got, src) {
			t.Errorf("%d threads: %v", threads, err)
		}
		// neither a smaller result nor less memory than needed is accepted
		if err := protect(func() { recompressInverse(threads, out.b, side.b, got[:len(got)-1], scratch) }); !errors.Is(err, ErrCorrupt) {
			t.Errorf("%d threads, short: %v", threads, err)
		}
		if err := protect(func() { recompressInverse(threads, out.b, side.b, got, scratch-1) }); !errors.Is(err, ErrCorrupt) {
			t.Errorf("%d threads, little memory: %v", threads, err)
		}
	}
}

func TestStream(t *testing.T) {
	src := load(t, "samples", "mixed.bin")
	for _, n := range []int{0, 1, 65535, 65536, 65537, 131072, len(src)} {
		opts := &Options{Level: 3, FrameSize: 65536}
		want, err := Compress(src[:n], opts)
		if err != nil {
			t.Fatal(err)
		}
		for _, step := range []int{1000, 65536, 1 << 20} {
			var b bytes.Buffer
			w, err := NewWriter(&b, opts)
			if err != nil {
				t.Fatal(err)
			}
			for p := src[:n]; len(p) > 0; {
				k := min(step, len(p))
				if m, err := w.Write(p[:k]); m != k || err != nil {
					t.Fatal(m, err)
				}
				p = p[k:]
			}
			if err := w.Close(); err != nil {
				t.Fatal(err)
			}
			if err := w.Close(); err != nil {
				t.Error("second Close:", err)
			}
			if _, err := w.Write([]byte{1}); !errors.Is(err, ErrClosed) {
				t.Error("write after Close:", err)
			}
			if !bytes.Equal(b.Bytes(), want) {
				t.Fatalf("%d bytes in steps of %d: the output differs from Compress", n, step)
			}
		}
		for name, r := range map[string]io.Reader{
			"plain": bytes.NewReader(want), "one byte": iotest.OneByteReader(bytes.NewReader(want)),
			"half": iotest.HalfReader(bytes.NewReader(want)), "data with EOF": iotest.DataErrReader(bytes.NewReader(want)),
		} {
			z, err := NewReader(r, nil)
			if err != nil {
				t.Fatal(err)
			}
			got, err := io.ReadAll(z)
			if err != nil || !bytes.Equal(got, src[:n]) {
				t.Errorf("%d bytes, %s: %v", n, name, err)
			}
			if k, err := z.Read(make([]byte, 5)); k != 0 || err != io.EOF {
				t.Errorf("after the end: %d, %v", k, err)
			}
		}
		// cut off anywhere: an error, never a silent end
		for _, cut := range []int{0, 1, 5, 17, len(want) / 2, len(want) - 1} {
			if cut >= len(want) {
				continue
			}
			if n > 65536 && cut > 0 {
				h, _ := getHeader(want)
				cut = min(cut+h.size+int(h.body), len(want)-1)
			}
			z, _ := NewReader(bytes.NewReader(want[:cut]), nil)
			if _, err := io.ReadAll(z); !errors.Is(err, ErrTruncated) {
				t.Errorf("%d bytes, cut at %d of %d: %v", n, cut, len(want), err)
			}
		}
	}
	broken := errors.New("broken pipe")
	z, _ := NewReader(iotest.ErrReader(broken), nil)
	if _, err := z.Read(make([]byte, 1)); !errors.Is(err, broken) {
		t.Error(err)
	}
	w, _ := NewWriter(failingWriter{broken}, &Options{Level: NoCompression, FrameSize: 65536})
	if _, err := w.Write(make([]byte, 65537)); !errors.Is(err, broken) {
		t.Error(err)
	}
	if err := w.Close(); !errors.Is(err, broken) {
		t.Error(err)
	}
	// foreign data behind a frame
	z, _ = NewReader(io.MultiReader(bytes.NewReader(load(t, "vectors", "tiny.txt.3.scheat")), bytes.NewReader([]byte("hello"))), nil)
	if _, err := io.ReadAll(z); !errors.Is(err, ErrFormat) {
		t.Error(err)
	}
}

type failingWriter struct{ err error }

func (w failingWriter) Write([]byte) (int, error) { return 0, w.err }

// ---------- the parts that are written differently than in C ----------

// refRls is the C code of rls.h, word for word.
type refRls struct {
	n    int
	w, h [rlsMax]float64
	p    [rlsMax][rlsMax]float64
}

func (r *refRls) init(n int) {
	r.n = n
	for i := range rlsMax {
		r.w[i] = 0
		for j := range rlsMax {
			r.p[i][j] = float64(b2i(i == j))
		}
	}
	r.w[0] = 1
}
func (r *refRls) update(err float64) {
	var g [rlsMax]float64
	d, tr, n := float64(rlsLambda), 0.0, r.n
	for j := range n {
		for i := range n {
			g[i] += float64(r.p[j][i] * r.h[j])
		}
	}
	for i := range n {
		d += float64(r.h[i] * g[i])
	}
	for i := range n {
		r.w[i] += float64(float64(g[i]*err) / d)
	}
	for i := range n {
		k := float64(g[i] / d)
		for j := range n {
			r.p[i][j] = float64(float64(r.p[i][j]-float64(k*g[j])) * rlsInvLambda)
		}
	}
	for i := range n {
		for j := range i {
			r.p[j][i] = r.p[i][j]
		}
		tr += r.p[i][i]
	}
	if !(tr > 0 && tr < 1e9) || !(r.w[0] > -1e6 && r.w[0] < 1e6) {
		r.init(n)
	}
}

func TestRls(t *testing.T) {
	rnd := newRand()
	for n := 1; n <= rlsMax; n++ {
		var a rls
		var b refRls
		a.init(n)
		b.init(n)
		for round := range 400 {
			for i := range n {
				x := float64(rnd.IntN(65536) - 32768)
				if round%7 < 3 {
					x /= 256
				}
				a.h[i], b.h[i] = x, x
			}
			s := 0.0
			for i := range n {
				s += float64(b.w[i] * b.h[i])
			}
			if p := a.predict(); p != s {
				t.Fatalf("n = %d, round %d: predicted %v instead of %v", n, round, p, s)
			}
			e := rnd.Float64()*1000 - 500
			a.update(e)
			b.update(e)
			for i := range n {
				if a.w[i] != b.w[i] {
					t.Fatalf("n = %d, round %d: weight %d is %v instead of %v", n, round, i, a.w[i], b.w[i])
				}
				for j := range i + 1 {
					if a.p[i][j] != b.p[i][j] {
						t.Fatalf("n = %d, round %d: matrix differs at %d, %d", n, round, i, j)
					}
				}
			}
		}
	}
}

func TestMixerKernels(t *testing.T) {
	rnd := newRand()
	for round := range 20000 {
		n := []int{16, 24, 32}[round%3]
		var w [3]weights
		var ref [3][mixIn]int32
		var x [mixIn]int32
		var xx [mixIn / 2]uint64
		for i := range x {
			x[i] = int32(rnd.IntN(2*2307+1) - 2307)
			for k := range w {
				ref[k][i] = int32(rnd.IntN(2*wMax+1) - wMax)
				if rnd.IntN(8) == 0 { // at the limits
					ref[k][i] = int32(rnd.IntN(2)*2*wMax - wMax)
				}
				w[k][i] = uint32(ref[k][i] + wMax)
			}
		}
		for i := range xx {
			xx[i] = uint64(int64(x[2*i]) + int64(x[2*i+1])<<32)
		}
		var want [3]int32
		for k := range ref {
			for i := range n {
				want[k] += ref[k][i] * x[i] >> 10
			}
		}
		a, b, c := dot3(&w[0], &w[1], &w[2], &x, n)
		if want != [3]int32{a, b, c} {
			t.Fatalf("dot3: %v instead of %v", [3]int32{a, b, c}, want)
		}
		if a, c := dot2(&w[0], &w[2], &x, n); a != want[0] || c != want[2] {
			t.Fatalf("dot2: %v, %v instead of %v", a, c, want)
		}
		e := int32(rnd.IntN(2*109053+1) - 109053)
		if round%4 != 0 {
			e /= 64
		}
		train(&w[0], &xx, e, n)
		for i := range n {
			v := min(max(ref[0][i]+(x[i]*e+8192)>>14, -wMax), wMax)
			if int32(w[0][i])-wMax != v {
				t.Fatalf("train: weight %d: %d + %d * %d gives %d instead of %d", i, ref[0][i], x[i], e, int32(w[0][i])-wMax, v)
			}
		}
	}
}

func TestSmallParts(t *testing.T) {
	rnd := newRand()
	b := make([]byte, 5000)
	for i := range b {
		b[i] = byte(rnd.IntN(3))
	}
	for range 3000 {
		n := rnd.IntN(2300)
		p, q := b[rnd.IntN(2000):], b[rnd.IntN(2000):]
		c, l := uint32(0), 0
		for i := range n {
			c += uint32(b2i(p[i] == q[i]))
		}
		for l < n && p[l] == q[l] {
			l++
		}
		if got := equalBytes(p[:n], q); got != c {
			t.Fatalf("equalBytes: %d instead of %d", got, c)
		}
		if got := matchLen(p, q, n); got != l {
			t.Fatalf("matchLen: %d instead of %d", got, l)
		}
	}
	for q := range uint32(1 << 16) {
		x := lzBit(q<<16 | q*31&65535)
		a, s := uint32(x)&65535, uint32(x)>>16
		if one := lzBit((s+(65535-s)>>7)<<16 | (a + (65535-a)>>4)); x.one() != one {
			t.Fatalf("lzBit.one: %#x: %#x instead of %#x", x, x.one(), one)
		}
		if zero := lzBit((s-s>>7)<<16 | (a - a>>4)); x.zero() != zero {
			t.Fatalf("lzBit.zero: %#x: %#x instead of %#x", x, x.zero(), zero)
		}
	}
	for n := range 100 { // XXH64 with known results
		b[n] = byte(n)
	}
	for n, want := range map[int]uint64{0: 0xEF46DB3751D8E999, 1: 0xE934A84ADB052768, 100: 0x6AC1E58032166597} {
		if h := xxh64(b[:n]); h != want {
			t.Errorf("xxh64 of %d bytes: %#x instead of %#x", n, h, want)
		}
	}
	if a := adler32([]byte("Wikipedia")); a != 0x11E60398 {
		t.Errorf("adler32: %#x", a)
	}
	if got := last8([]byte("abcdefghij"), 10); got != binary.BigEndian.Uint64([]byte("cdefghij")) {
		t.Errorf("last8: %#x", got)
	}
}
