package scheat

import (
	"fmt"
	"testing"
)

func BenchmarkCompress(b *testing.B) {
	for _, name := range []string{"english.txt", "program.exe", "photo.bmp", "stereo16.wav", "photo.jpg", "office.zip"} {
		src := load(b, "samples", name)
		for _, l := range []int{1, 3, 5, 7} {
			b.Run(fmt.Sprintf("%s/%d", name, l), func(b *testing.B) {
				b.SetBytes(int64(len(src)))
				for b.Loop() {
					if _, err := Compress(src, &Options{Level: l, Threads: 1}); err != nil {
						b.Fatal(err)
					}
				}
			})
		}
	}
}

func BenchmarkDecompress(b *testing.B) {
	for _, name := range []string{"english.txt", "program.exe", "photo.bmp", "stereo16.wav", "photo.jpg", "office.zip"} {
		src := load(b, "samples", name)
		for _, l := range []int{3, 7} {
			c := load(b, "vectors", fmt.Sprintf("%s.%d.scheat", name, l))
			b.Run(fmt.Sprintf("%s/%d", name, l), func(b *testing.B) {
				b.SetBytes(int64(len(src)))
				for b.Loop() {
					if _, err := Decompress(c, &DecompressOptions{Threads: 1}); err != nil {
						b.Fatal(err)
					}
				}
			})
		}
	}
}
