package scheat

import (
	"bytes"
	"encoding/binary"
	"math"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// addSmall adds the small files of a test data directory to the corpus.
func addSmall(f *testing.F, dir string, add func(name string, b []byte)) {
	files, _ := filepath.Glob(filepath.Join(testdata, dir, "*"))
	for _, name := range files {
		if b, err := os.ReadFile(name); err == nil && len(b) < 16<<10 && !strings.HasSuffix(name, ".txt") {
			add(name, b)
		}
	}
}

// repair recomputes the checksum of the header, so that the fuzzer gets past it.
func repair(b []byte) []byte {
	if len(b) < 8 {
		return b
	}
	b = bytes.Clone(b)
	copy(b, "SCHT")
	p := 6
	for k := 0; k < 3 && p < len(b); p++ {
		if b[p] < 128 {
			k++
		}
	}
	if p+2 <= len(b) {
		binary.LittleEndian.PutUint16(b[p:], uint16(xxh64(b[:p])))
	}
	return b
}

// Damaged and hostile archives: must never crash, hang or read out of bounds.
func FuzzDecompress(f *testing.F) {
	addSmall(f, "vectors", func(_ string, b []byte) { f.Add(b) })
	f.Fuzz(func(t *testing.T, b []byte) {
		opts := &DecompressOptions{Threads: 1, MaxOutput: 1 << 20, MaxMemory: 256 << 20}
		used := netUsed.Load()
		for _, b := range [][]byte{b, repair(b)} {
			out, err := Decompress(b, opts)
			if err == nil && len(out) > 1<<20 {
				t.Fatal("limit ignored")
			}
		}
		if netUsed.Load() != used {
			t.Fatal("a run-time error had to be recovered")
		}
	})
}

// Any input must survive compression, whatever it pretends to be.
func FuzzRoundtrip(f *testing.F) {
	addSmall(f, "samples", func(_ string, b []byte) {
		f.Add(b, byte(3))
		f.Add(b, byte(7))
	})
	f.Fuzz(func(t *testing.T, b []byte, l byte) {
		opts := &Options{Level: apiLevel(int(l % 8)), Threads: 1} // 8 and 9 use the same code with more memory
		used := netUsed.Load()
		c, err := Compress(b, opts)
		if err != nil {
			t.Fatal(err)
		}
		if len(c) > CompressBound(len(b)) {
			t.Fatal("the bound is wrong")
		}
		d, err := Decompress(c, nil)
		if err != nil || !bytes.Equal(d, b) {
			t.Fatalf("not restored: %v", err)
		}
		if netUsed.Load() != used {
			t.Fatal("internal error or dropped layer")
		}
	})
}

// The parsers for foreign formats see arbitrary data: what they accept has to
// be rebuilt exactly.
func FuzzStreams(f *testing.F) {
	addSmall(f, "samples", func(_ string, b []byte) { f.Add(b) })
	f.Fuzz(func(t *testing.T, b []byte) {
		initTables()
		var h hints
		scratch, used := uint64(0), netUsed.Load()
		if err := protect(func() {
			fresh := []span{{0, len(b)}}
			recompressForward(1, b, 1<<24, &h, &fresh, &scratch)
			h.scan(b)
			h.sort()
		}); err != nil {
			t.Fatal(err)
		}
		if netUsed.Load() != used {
			t.Fatal("internal error or dropped layer")
		}
		if j, _, n := jpegParse(b); j != nil && (n > len(b) || j.coefBytes > math.MaxInt32) {
			t.Fatal("jpegParse")
		}
	})
}
