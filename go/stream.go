package scheat

import (
	"errors"
	"io"
)

// Writer compresses what is written to it. It collects one frame at a time
// ([Options].FrameSize bytes), so the output is the same as that of [Compress].
type Writer struct {
	w      io.Writer
	s      *settings
	buf    []byte
	frames int
	err    error
}

// NewWriter returns a Writer that writes compressed data to w. If opts is nil,
// the default settings are used. The caller must call Close when done.
func NewWriter(w io.Writer, opts *Options) (*Writer, error) {
	s, err := opts.settings()
	if err != nil {
		return nil, err
	}
	return &Writer{w: w, s: s}, nil
}

// Write takes in p. Compressed data is written to the underlying writer whenever a frame is full.
func (z *Writer) Write(p []byte) (n int, err error) {
	if z.err != nil {
		return 0, z.err
	}
	for len(p) > 0 {
		if len(z.buf) == z.s.frameSize {
			if err := z.flush(); err != nil {
				return n, err
			}
		}
		k := min(len(p), z.s.frameSize-len(z.buf))
		z.buf = append(z.buf, p[:k]...)
		p = p[k:]
		n += k
	}
	return n, nil
}

func (z *Writer) flush() error {
	f, err := z.s.frame(z.buf)
	if err == nil {
		var n int
		if n, err = z.w.Write(f); err == nil && n < len(f) {
			err = io.ErrShortWrite
		}
	}
	z.buf = z.buf[:0]
	z.frames++
	z.err = err
	return err
}

// Close compresses and writes what is left. It does not close the underlying
// writer. Without any data written before, the output is a valid, empty frame.
func (z *Writer) Close() error {
	if z.err != nil {
		if z.err == ErrClosed {
			return nil
		}
		return z.err
	}
	if len(z.buf) > 0 || z.frames == 0 {
		if err := z.flush(); err != nil {
			return err
		}
	}
	z.buf = nil
	z.err = ErrClosed
	return nil
}

// Reader decompresses a stream, one frame at a time. The content of a frame is
// handed out only after its checksum was verified.
type Reader struct {
	r     io.Reader
	opts  DecompressOptions
	head  []byte // bytes read ahead: the start of the next frame
	body  []byte
	frame []byte // decoded, memory reused
	out   []byte // the part of it not yet handed out
	total uint64
	begun bool
	err   error
}

// NewReader returns a Reader for the compressed data from r. If opts is nil,
// there are no limits. The error is always nil at present: headers are read by the first Read.
func NewReader(r io.Reader, opts *DecompressOptions) (*Reader, error) {
	z := &Reader{r: r}
	if opts != nil {
		z.opts = *opts
	}
	return z, nil
}

// Read implements [io.Reader]. It returns [io.EOF] at the end of the last frame.
func (z *Reader) Read(p []byte) (int, error) {
	if len(p) == 0 {
		return 0, nil
	}
	for len(z.out) == 0 {
		if z.err == nil {
			z.err = z.next()
		}
		if z.err != nil {
			return 0, z.err
		}
	}
	n := copy(p, z.out)
	z.out = z.out[n:]
	return n, nil
}

// next reads and decodes the next frame.
func (z *Reader) next() error {
	var h header
	for {
		var err error
		if h, err = getHeader(z.head); err == nil {
			break
		} else if err != ErrTruncated || len(z.head) >= headerMax {
			return err
		}
		// more than a header may be read here: the rest belongs to the body, or
		// even to the next frame
		var b [headerMax]byte
		n, err := io.ReadAtLeast(z.r, b[:headerMax-len(z.head)], 1)
		z.head = append(z.head, b[:n]...)
		if n == 0 {
			if err != io.EOF {
				return err
			}
			if len(z.head) == 0 && z.begun {
				return io.EOF
			}
			return ErrTruncated
		}
	}
	z.begun = true
	z.total += h.content
	if err := z.opts.check(&h, z.total); err != nil {
		return err
	}
	rest := z.head[h.size:]
	if h.body < uint64(len(rest)) {
		z.body = append(z.body[:0], rest[:h.body]...)
		z.head = append(z.head[:0], rest[h.body:]...)
	} else {
		z.body = append(z.body[:0], rest...)
		z.head = z.head[:0]
		if err := z.fill(h.body); err != nil {
			return err
		}
	}
	z.frame, z.out = z.frame[:0], nil
	out, err := appendFrame(z.frame, &h, z.body, z.opts.threads(&h))
	if err != nil {
		return err
	}
	z.frame, z.out = out, out
	return nil
}

// fill reads until z.body has n bytes. The memory grows with the data that
// really arrives: n may be a lie.
func (z *Reader) fill(n uint64) error {
	for uint64(len(z.body)) < n {
		at := len(z.body)
		if at == cap(z.body) {
			z.body = append(z.body, make([]byte, max(at, 1<<16))...)[:at]
		}
		k := int(min(uint64(cap(z.body)-at), n-uint64(at)))
		got, err := io.ReadFull(z.r, z.body[at:at+k])
		z.body = z.body[:at+got]
		if errors.Is(err, io.EOF) || errors.Is(err, io.ErrUnexpectedEOF) {
			return ErrTruncated
		}
		if err != nil {
			return err
		}
	}
	return nil
}
