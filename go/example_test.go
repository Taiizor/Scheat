package scheat_test

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"log"
	"strings"

	scheat "github.com/Taiizor/Scheat/go"
)

func Example() {
	text := []byte(strings.Repeat("To be, or not to be, that is the question. ", 100))

	packed, err := scheat.Compress(text, nil)
	if err != nil {
		log.Fatal(err)
	}
	original, err := scheat.Decompress(packed, nil)
	if err != nil {
		log.Fatal(err)
	}
	fmt.Println(len(text), "->", len(packed), "->", len(original))
	// Output: 4300 -> 105 -> 4300
}

func ExampleCompress_level() {
	data := []byte(strings.Repeat("0123456789abcdef", 1000))
	for _, level := range []int{scheat.NoCompression, scheat.BestSpeed, scheat.DefaultLevel, scheat.BestCompression} {
		packed, err := scheat.Compress(data, &scheat.Options{Level: level})
		if err != nil {
			log.Fatal(err)
		}
		fmt.Println(level, len(packed) < len(data))
	}
	// Output:
	// -1 false
	// 1 true
	// 5 true
	// 9 true
}

// Data from an untrusted source should only be decompressed with limits.
func ExampleDecompress_limits() {
	packed, err := scheat.Compress(make([]byte, 10_000_000), nil)
	if err != nil {
		log.Fatal(err)
	}
	_, err = scheat.Decompress(packed, &scheat.DecompressOptions{
		MaxOutput: 1 << 20, // 1 MiB
		MaxMemory: 1 << 30, // 1 GiB
	})
	fmt.Println(errors.Is(err, scheat.ErrLimit))
	// Output: true
}

func ExampleInfo() {
	packed, err := scheat.Compress([]byte("hello, hello, hello, hello, hello"), &scheat.Options{Level: 7})
	if err != nil {
		log.Fatal(err)
	}
	info, err := scheat.Info(packed)
	if err != nil {
		log.Fatal(err)
	}
	fmt.Println(info.ContentSize, info.FrameSize == int64(len(packed)), info.Level)
	// Output: 33 true 7
}

func ExampleNewWriter() {
	var file bytes.Buffer // usually an *os.File

	w, err := scheat.NewWriter(&file, &scheat.Options{Level: 3})
	if err != nil {
		log.Fatal(err)
	}
	for i := range 1000 {
		fmt.Fprintf(w, "line %d\n", i)
	}
	if err := w.Close(); err != nil { // writes what is left: do not ignore the error
		log.Fatal(err)
	}

	r, err := scheat.NewReader(&file, nil)
	if err != nil {
		log.Fatal(err)
	}
	n, err := io.Copy(io.Discard, r)
	fmt.Println(n, err)
	// Output: 8890 <nil>
}
