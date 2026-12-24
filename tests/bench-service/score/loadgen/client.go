package main

import (
	"bufio"
	"bytes"
	"errors"
	"fmt"
	"io"
	"net"
	"os"
	"syscall"
	"time"
)

type outcome int

const (
	resOK outcome = iota
	resTimeout
	resError
)

var errProto = errors.New("protocol error")

// response is what the workload checks see. A stream body is verified while
// it arrives and is not buffered.
type response struct {
	status    int
	mediaType []byte
	challenge []byte
	close     bool
	firstByte int64 // mono ns of the first body byte (streams)
	streamLen int64
	streamBad bool
}

type client struct {
	cfg     *config
	conn    net.Conn
	br      *bufio.Reader
	req     []byte
	body    []byte
	expect  []byte
	ct      []byte
	chal    []byte
	chunk   []byte
	local   string
	st      []*stats // one per phase
	freeAt  int64
	everCon bool
	tot     tally
	ids     []uint64 // of the answers whose id has to be unique
}

func newClient(cfg *config) *client {
	c := &client{cfg: cfg, req: make([]byte, 0, 8192), body: make([]byte, 0, 4096), expect: make([]byte, 0, 256)}
	return c
}

// counters makes one set per phase. It takes 260 KiB or more, so only the
// clients of the goroutine engine get their own; a lane's clients share one.
func (cfg *config) counters() []*stats {
	var all []*stats
	for range cfg.phases {
		all = append(all, newStats())
	}
	return all
}

// local source address selection and the paced reader's small receive buffer.
func dialer(source string, rcvbuf int) net.Dialer {
	d := net.Dialer{Timeout: time.Second}
	if source != "" {
		d.LocalAddr = &net.TCPAddr{IP: net.ParseIP(source)}
	}
	d.Control = func(_, _ string, raw syscall.RawConn) error {
		return raw.Control(func(fd uintptr) {
			if source != "" {
				// Leave the port to connect, which knows the server's port too. bind
				// would avoid every port that the previous run left in TIME_WAIT.
				const bindAddressNoPort = 24
				syscall.SetsockoptInt(int(fd), syscall.IPPROTO_IP, bindAddressNoPort, 1)
			}
			if rcvbuf > 0 {
				syscall.SetsockoptInt(int(fd), syscall.SOL_SOCKET, syscall.SO_RCVBUF, rcvbuf)
			}
		})
	}
	return d
}

func (c *client) connect(rcvbuf int) error {
	if c.conn != nil {
		return nil
	}
	d := dialer("", rcvbuf)
	if !c.everCon {
		// Before the run: a full accept queue drops the handshake, and the kernel
		// tries again after one second and after three.
		d.Timeout = 5 * time.Second
	}
	conn, err := d.Dial("tcp", c.cfg.addr)
	if err != nil {
		return err
	}
	if tc, ok := conn.(*net.TCPConn); ok {
		tc.SetNoDelay(true)
	}
	c.conn = conn
	if c.br == nil {
		c.br = bufio.NewReaderSize(conn, 16<<10)
	} else {
		c.br.Reset(conn)
	}
	if host, _, err := net.SplitHostPort(conn.LocalAddr().String()); err == nil {
		c.local = host
	}
	c.everCon = true
	return nil
}

func (c *client) drop() {
	if c.conn != nil {
		c.conn.Close()
		c.conn = nil
	}
}

func (c *client) roundTrip(k *kind, deadline time.Time) (resp response, res outcome) {
	if k.fresh {
		c.drop()
	}
	if err := c.connect(k.rcvbuf); err != nil {
		time.Sleep(time.Millisecond)
		return resp, resError
	}
	c.conn.SetDeadline(deadline)
	if _, err := c.conn.Write(c.req); err != nil {
		return resp, c.fail(err)
	}
	if err := c.readResponse(k, &resp); err != nil {
		return resp, c.fail(err)
	}
	if resp.close || k.fresh {
		c.drop()
	}
	return resp, resOK
}

func (c *client) fail(err error) outcome {
	if os.Getenv("LOADGEN_DEBUG") != "" {
		fmt.Fprintln(os.Stderr, "loadgen:", mono()/1e6, "ms:", err)
	}
	c.drop()
	if errors.Is(err, os.ErrDeadlineExceeded) {
		return resTimeout
	}
	return resError
}

func trimSpace(b []byte) []byte {
	for len(b) > 0 && (b[0] == ' ' || b[0] == '\t') {
		b = b[1:]
	}
	for len(b) > 0 && (b[len(b)-1] == ' ' || b[len(b)-1] == '\t' || b[len(b)-1] == '\r' || b[len(b)-1] == '\n') {
		b = b[:len(b)-1]
	}
	return b
}

func parseInt(b []byte, base int) (int64, bool) {
	if len(b) == 0 {
		return 0, false
	}
	var v int64
	for _, ch := range b {
		var d int64
		switch {
		case ch >= '0' && ch <= '9':
			d = int64(ch - '0')
		case base == 16 && ch >= 'a' && ch <= 'f':
			d = int64(ch-'a') + 10
		case base == 16 && ch >= 'A' && ch <= 'F':
			d = int64(ch-'A') + 10
		default:
			return 0, false
		}
		v = v*int64(base) + d
		if v > 1<<40 {
			return 0, false
		}
	}
	return v, true
}

func (c *client) readResponse(k *kind, r *response) error {
	line, err := c.br.ReadSlice('\n')
	if err != nil {
		return err
	}
	if len(line) < 12 || !bytes.HasPrefix(line, []byte("HTTP/1.")) {
		return errProto
	}
	code, ok := parseInt(line[9:12], 10)
	if !ok {
		return errProto
	}
	r.status = int(code)
	r.close = line[7] == '0'
	contentLength := int64(-1)
	chunked := false
	c.ct, c.chal = c.ct[:0], c.chal[:0]
	for {
		line, err = c.br.ReadSlice('\n')
		if err != nil {
			return err
		}
		if len(line) <= 2 {
			break
		}
		colon := bytes.IndexByte(line, ':')
		if colon <= 0 {
			return errProto
		}
		name := line[:colon]
		value := trimSpace(line[colon+1:])
		switch {
		case bytes.EqualFold(name, []byte("content-length")):
			v, ok := parseInt(value, 10)
			if !ok {
				return errProto
			}
			contentLength = v
		case bytes.EqualFold(name, []byte("transfer-encoding")):
			chunked = bytes.EqualFold(value, []byte("chunked"))
		case bytes.EqualFold(name, []byte("connection")):
			if bytes.EqualFold(value, []byte("close")) {
				r.close = true
			} else if bytes.EqualFold(value, []byte("keep-alive")) {
				r.close = false
			}
		case bytes.EqualFold(name, []byte("content-type")):
			v := value
			if i := bytes.IndexByte(v, ';'); i >= 0 {
				v = trimSpace(v[:i])
			}
			c.ct = append(c.ct, v...)
		case bytes.EqualFold(name, []byte("www-authenticate")):
			c.chal = append(c.chal, value...)
		}
	}
	r.mediaType, r.challenge = c.ct, c.chal
	c.body = c.body[:0]
	stream := k.blocks > 0 && r.status == 200
	sink := streamSink{client: c, k: k, r: r}
	switch {
	case r.status == 204 || r.status == 304 || (r.status >= 100 && r.status < 200):
	case chunked:
		for {
			line, err = c.br.ReadSlice('\n')
			if err != nil {
				return err
			}
			sz := trimSpace(line)
			if i := bytes.IndexByte(sz, ';'); i >= 0 {
				sz = sz[:i]
			}
			size, ok := parseInt(sz, 16)
			if !ok {
				return errProto
			}
			if size == 0 {
				for { // trailers
					line, err = c.br.ReadSlice('\n')
					if err != nil {
						return err
					}
					if len(line) <= 2 {
						break
					}
				}
				break
			}
			if stream {
				err = sink.consume(size)
			} else {
				err = c.readBody(size)
			}
			if err != nil {
				return err
			}
			if _, err = c.br.Discard(2); err != nil {
				return err
			}
		}
	case contentLength >= 0:
		if stream {
			return sink.consume(contentLength)
		}
		return c.readBody(contentLength)
	default: // until close: not a form either service uses
		r.close = true
		return errProto
	}
	return nil
}

func (c *client) readBody(size int64) error {
	if int64(len(c.body))+size > maxBody {
		return errProto
	}
	need := len(c.body) + int(size)
	if cap(c.body) < need {
		nb := make([]byte, len(c.body), need*2)
		copy(nb, c.body)
		c.body = nb
	}
	_, err := io.ReadFull(c.br, c.body[len(c.body):need])
	c.body = c.body[:need]
	return err
}

const (
	maxBody    = 1 << 20
	blockBytes = 4096
	pauseEvery = 65536
	pausedFor  = 20 * time.Millisecond
)

var blockTail = func() []byte {
	b := make([]byte, blockBytes)
	for i := range b {
		b[i] = byte(i % 251)
	}
	return b
}()

// streamSink verifies the W9 blocks in order as they arrive and paces the
// slow reader class.
type streamSink struct {
	client *client
	k      *kind
	r      *response
}

func (s *streamSink) consume(size int64) error {
	c := s.client
	if c.chunk == nil {
		c.chunk = make([]byte, 8192)
	}
	total := int64(s.k.blocks) * blockBytes
	for size > 0 {
		n := int64(len(c.chunk))
		if size < n {
			n = size
		}
		if s.k.paced {
			if left := pauseEvery - s.r.streamLen%pauseEvery; left < n {
				n = left
			}
		}
		got, err := c.br.Read(c.chunk[:n])
		if err != nil {
			return err
		}
		if s.r.streamLen == 0 {
			s.r.firstByte = mono()
		}
		p := c.chunk[:got]
		for len(p) > 0 {
			pos := s.r.streamLen
			block, off := pos/blockBytes, pos%blockBytes
			m := int64(len(p))
			if blockBytes-off < m {
				m = blockBytes - off
			}
			if off < 4 {
				if 4-off < m {
					m = 4 - off
				}
				for i := int64(0); i < m; i++ {
					if p[i] != byte(uint32(block)>>(8*(3-(off+i)))) {
						s.r.streamBad = true
					}
				}
			} else if !bytes.Equal(p[:m], blockTail[off:off+m]) {
				s.r.streamBad = true
			}
			s.r.streamLen += m
			p = p[m:]
		}
		size -= int64(got)
		if s.k.paced && s.r.streamLen%pauseEvery == 0 && s.r.streamLen < total {
			time.Sleep(pausedFor)
		}
	}
	return nil
}

func (c *client) attach(conn net.Conn) {
	c.conn = conn
	c.br = bufio.NewReaderSize(conn, 512)
	if host, _, err := net.SplitHostPort(conn.LocalAddr().String()); err == nil {
		c.local = host
	}
}
