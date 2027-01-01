package scheat

import (
	"bufio"
	"bytes"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

const testdata = "../testdata"

// vector is one line of the list of what every implementation must produce.
type vector struct {
	name       string
	level      int
	size       int
	hash       string
	packed     int
	packedHash string
}

func (v vector) options() *Options { return &Options{Level: apiLevel(v.level)} }

// apiLevel converts a level of the format (0: stored) to Options.Level.
func apiLevel(l int) int {
	if l == 0 {
		return NoCompression
	}
	return l
}

func vectors(t testing.TB) []vector {
	t.Helper()
	f, err := os.Open(filepath.Join(testdata, "vectors", "manifest.txt"))
	if errors.Is(err, os.ErrNotExist) {
		t.Skip("the test data of the Scheat repository (../testdata) is not available")
	}
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	var list []vector
	for s := bufio.NewScanner(f); s.Scan(); {
		if strings.HasPrefix(s.Text(), "#") {
			continue
		}
		var v vector
		if _, err := fmt.Sscan(s.Text(), &v.name, &v.level, &v.size, &v.hash, &v.packed, &v.packedHash); err != nil {
			t.Fatalf("manifest.txt: %q: %v", s.Text(), err)
		}
		list = append(list, v)
	}
	if len(list) < 50 {
		t.Fatalf("only %d vectors", len(list))
	}
	return list
}

func load(t testing.TB, elem ...string) []byte {
	t.Helper()
	b, err := os.ReadFile(filepath.Join(append([]string{testdata}, elem...)...))
	if errors.Is(err, os.ErrNotExist) {
		t.Skip("the test data of the Scheat repository (../testdata) is not available")
	}
	if err != nil {
		t.Fatal(err)
	}
	return b
}

// sample loads a sample of the manifest. "generated" is enough text to be sorted, in two sections.
func sample(t testing.TB, name string) []byte {
	t.Helper()
	if name != "generated" {
		return load(t, "samples", name)
	}
	text := load(t, "samples", "english.txt")
	var out []byte
	for x := uint32(1); len(out) < 4300000; {
		x = x*1103515245 + 12345
		at := int(x>>8) % (len(text) - 64)
		out = append(out, text[at:at+4+int(x>>27)]...)
	}
	return out[:4300000]
}

// The tables hold the only results of floating point code that can be checked
// without a signal: a wrong entry here explains every other failure.
func TestTables(t *testing.T) {
	initTables()
	var b buf
	for _, v := range stretchTab {
		b.varint(uint64(uint16(v)))
	}
	for _, v := range squashTab[:3074] {
		b.varint(uint64(v))
	}
	for _, v := range costTab {
		b.varint(uint64(v))
	}
	if h := xxh64(b.b); h != tablesHash {
		t.Errorf("tables hash to %#x instead of %#x", h, uint64(tablesHash))
	}
}

// Every implementation must produce exactly these archives, and read them.
func TestVectors(t *testing.T) {
	for _, v := range vectors(t) {
		t.Run(fmt.Sprintf("%s/%d", v.name, v.level), func(t *testing.T) {
			src := sample(t, v.name)
			if len(src) != v.size || fmt.Sprintf("%016x", xxh64(src)) != v.hash {
				t.Fatal("the sample itself changed")
			}
			packed, err := Compress(src, v.options())
			if err != nil {
				t.Fatal(err)
			}
			if h := fmt.Sprintf("%016x", xxh64(packed)); len(packed) != v.packed || h != v.packedHash {
				t.Errorf("%d bytes, hash %s, instead of %d bytes, hash %s", len(packed), h, v.packed, v.packedHash)
			}
			// the stored files for two levels, our own output for the others
			if v.level == 3 || v.level == 7 {
				packed = load(t, "vectors", fmt.Sprintf("%s.%d.scheat", v.name, v.level))
			}
			out, err := Decompress(packed, nil)
			if err != nil {
				t.Fatalf("decompress: %v", err)
			}
			if !bytes.Equal(out, src) {
				t.Error("decompress: wrong content")
			}
		})
	}
}

const tablesHash = 0xdf4d6f7b2e6bfa5a // from the C library
