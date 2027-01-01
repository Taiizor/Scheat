// Package scheat compresses data without loss, and looks inside it to do so
// better: compressed streams in PDF, ZIP and Office files, PNG, JPEG and GIF
// pictures are taken apart and rebuilt bit for bit, pictures and sound are
// predicted sample by sample, everything else is modelled with an LZ77 coder
// or by context mixing.
//
// It is a native Go implementation, without cgo, assembly or unsafe, of the
// Scheat format. For the same input and level its output is identical, byte for
// byte, to that of the C library, whatever the processor or the number of threads.
//
// [Compress] and [Decompress] work on data in memory. [Writer] and [Reader]
// work on streams, holding one frame (64 to 512 MiB, see [Options]) at a time.
package scheat

import (
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"math"
	"slices"
)

// Errors returned by this package. Use [errors.Is] to test for them.
var (
	// ErrFormat: the data is not in Scheat format.
	ErrFormat = errors.New("scheat: not in Scheat format")
	// ErrVersion: the data was written by a newer, incompatible version.
	ErrVersion = errors.New("scheat: written by a newer version")
	// ErrCorrupt: the data is damaged.
	ErrCorrupt = errors.New("scheat: data is damaged")
	// ErrChecksum: the data could be decoded, but the result does not match its checksum.
	ErrChecksum = errors.New("scheat: checksum mismatch: data is damaged")
	// ErrTruncated: the input ends inside a frame. It wraps [io.ErrUnexpectedEOF].
	ErrTruncated = fmt.Errorf("scheat: unexpected end of data: %w", io.ErrUnexpectedEOF)
	// ErrLimit: a limit in [DecompressOptions] was exceeded, or the data does
	// not fit into the address space of a 32-bit system.
	ErrLimit = errors.New("scheat: a configured limit was exceeded")
	// ErrOption: an option has an invalid value.
	ErrOption = errors.New("scheat: invalid option")
	// ErrClosed: the Writer was already closed.
	ErrClosed = errors.New("scheat: already closed")
)

// Version is the version of this module.
const Version = "1.5.0"

const (
	// DefaultLevel is the level used if [Options] is nil or its Level is 0.
	DefaultLevel = 5
	// NoCompression, as [Options].Level, only stores the data and adds a
	// checksum. It is what the command line tool calls level 0; [Info] reports it as 0.
	NoCompression = -1
	// BestSpeed and BestCompression are the ends of the scale of levels.
	BestSpeed       = 1
	BestCompression = 9

	// MaxFrameSize is the largest possible [Options].FrameSize.
	MaxFrameSize = frameMax
)

// Options are the settings for compression. The zero value, like a nil
// pointer, stands for the default settings.
type Options struct {
	// Level selects the balance between speed and size, from 1 (fastest) to 9
	// (smallest). 0, the zero value, means DefaultLevel. To store data without
	// compressing it (level 0 of the command line tool), use NoCompression.
	//
	// Levels 1 to 5 decompress quickly. From level 6 on, decompressing takes
	// about as long as compressing. Level 6 is an exception for prose and
	// databases, which it handles about ten times as fast.
	Level int

	// Threads is the number of goroutines that work at the same time. 0 means
	// one per available processor. The output never depends on it.
	Threads int

	// NoRecompress keeps Scheat from looking inside PDF, ZIP, PNG, JPEG, ...
	NoRecompress bool

	// FrameSize is the number of input bytes per frame. Frames are independent
	// of each other, and one of them has to fit into memory several times.
	// 0 means a size chosen by level: 64 MiB for levels up to 4, 256 MiB up to 8,
	// 512 MiB for level 9. Values below 64 KiB are raised
	// to 64 KiB, values above MaxFrameSize are an error.
	FrameSize int
}

// DecompressOptions are the settings for decompression. The zero value, like a
// nil pointer, means one goroutine per processor and no limits.
//
// Set both limits when the data comes from an untrusted source: a few bytes can
// ask for gigabytes, and a Go program cannot recover from running out of memory.
type DecompressOptions struct {
	// Threads is the number of goroutines that work at the same time. 0 means
	// one per available processor.
	Threads int

	// MaxOutput is the largest number of bytes to produce, in total. 0: no limit.
	MaxOutput uint64

	// MaxMemory refuses frames that need more memory, in bytes, to be
	// decompressed with one thread, and reduces the number of threads for the
	// others to stay near it. The compressed data and what the garbage collector
	// has not freed yet come on top. 0: no limit.
	MaxMemory uint64
}

// settings are checked options.
type settings struct {
	level, threads, frameSize int
	noRecompress              bool
}

func (o *Options) settings() (*settings, error) {
	if o == nil {
		o = &Options{}
	}
	s := &settings{level: o.Level, threads: fixThreads(o.Threads), frameSize: o.FrameSize, noRecompress: o.NoRecompress}
	switch {
	case o.Level == 0:
		s.level = DefaultLevel
	case o.Level == NoCompression:
		s.level = 0
	case o.Level < 0 || o.Level > BestCompression:
		return nil, fmt.Errorf("%w: level %d", ErrOption, o.Level)
	}
	switch {
	case o.FrameSize < 0 || o.FrameSize > MaxFrameSize:
		return nil, fmt.Errorf("%w: frame size %d", ErrOption, o.FrameSize)
	case o.FrameSize == 0:
		s.frameSize = levels[s.level].frame
	}
	s.frameSize = max(s.frameSize, 65536)
	return s, nil
}

// frame compresses src as one frame.
func (s *settings) frame(src []byte) (out []byte, err error) {
	initTables()
	err = protect(func() { out = compressFrame(src, s, 0) })
	return out, err
}

// Compress returns src in compressed form. If opts is nil, the default settings are used.
// src is not modified.
func Compress(src []byte, opts *Options) ([]byte, error) {
	s, err := opts.settings()
	if err != nil {
		return nil, err
	}
	if len(src) <= s.frameSize {
		return s.frame(src)
	}
	var out []byte
	for len(src) > 0 {
		n := min(len(src), s.frameSize)
		f, err := s.frame(src[:n:n])
		if err != nil {
			return nil, err
		}
		out = append(out, f...)
		src = src[n:]
	}
	return out, nil
}

// CompressBound returns the largest possible size of the output of [Compress]
// for n input bytes.
func CompressBound(n int) int { return n + (n/65536+1)*(headerMax+8) }

// check applies the limits; total is the size of the output including this frame.
func (d *DecompressOptions) check(h *header, total uint64) error {
	if d != nil && ((d.MaxOutput != 0 && total > d.MaxOutput) || (d.MaxMemory != 0 && h.memory<<20 > d.MaxMemory)) {
		return ErrLimit
	}
	return nil
}

// threads is the number of goroutines for the frame with the header h: with a
// memory limit, only as many as fit, because every one needs models of its own.
func (d *DecompressOptions) threads(h *header) int {
	if d == nil {
		return fixThreads(0)
	}
	n := fixThreads(d.Threads)
	if d.MaxMemory != 0 && h.memory != 0 {
		n = int(min(uint64(n), d.MaxMemory/(h.memory<<20)))
	}
	return n
}

// appendFrame decodes the frame with the header h and the given body and appends its content to out.
func appendFrame(out []byte, h *header, body []byte, threads int) ([]byte, error) {
	initTables()
	n, at := int(h.content), len(out)
	err := protect(func() {
		decompressFrame(body, h, threads, func() []byte {
			out = slices.Grow(out, n)[:at+n]
			return out[at:]
		})
	})
	if err != nil {
		if errors.As(err, new(*internalError)) {
			err = ErrCorrupt
		}
		return nil, err
	}
	if sum := body[len(body)-8:]; xxh64(out[at:]) != binary.LittleEndian.Uint64(sum) {
		return nil, ErrChecksum
	}
	return out, nil
}

// Decompress returns the original of the compressed data src, which may consist
// of several frames. If opts is nil, there are no limits. src is not modified.
func Decompress(src []byte, opts *DecompressOptions) ([]byte, error) {
	// check all headers and limits before the work starts
	total := uint64(0)
	if len(src) == 0 {
		return nil, ErrTruncated
	}
	for b := src; len(b) > 0; {
		h, err := getHeader(b)
		if err != nil {
			return nil, err
		}
		if h.body > uint64(len(b)-h.size) {
			return nil, ErrTruncated
		}
		total += h.content
		if err := opts.check(&h, total); err != nil {
			return nil, err
		}
		b = b[h.size+int(h.body):]
	}
	if total > math.MaxInt/2 {
		return nil, ErrLimit
	}
	var out []byte
	for b := src; len(b) > 0; {
		h, err := getHeader(b)
		if err != nil {
			return nil, err
		}
		end := h.size + int(h.body)
		if out == nil && h.content < total {
			// several frames: ask for everything at once, unless the headers claim too much
			out = make([]byte, 0, min(total, 64*uint64(len(src))))
		}
		if out, err = appendFrame(out, &h, b[h.size:end:end], opts.threads(&h)); err != nil {
			return nil, err
		}
		b = b[end:]
	}
	if out == nil {
		out = []byte{}
	}
	return out, nil
}

// FrameInfo describes a frame. See [Info].
type FrameInfo struct {
	ContentSize int64 // size of the original data
	FrameSize   int64 // size of the frame, including its header: the next one starts here
	Memory      int64 // memory needed to decompress it with one thread, in bytes, without the compressed data
	Level       int   // level it was compressed with, 0 to 9; 0 stands for NoCompression
	Archive     bool  // the content is a tar stream made by the command line tool
}

// HeaderMax is the number of bytes that always suffices for [Info].
const HeaderMax = headerMax

// Info reads the header of the frame at the start of src. It returns
// [ErrTruncated] if src is too short; [HeaderMax] bytes are always enough.
func Info(src []byte) (FrameInfo, error) {
	h, err := getHeader(src)
	if err != nil {
		return FrameInfo{}, err
	}
	return FrameInfo{
		ContentSize: int64(h.content),
		FrameSize:   int64(h.size) + int64(h.body),
		Memory:      int64(h.memory << 20),
		Level:       h.level,
		Archive:     h.flags&flagArchive != 0,
	}, nil
}
