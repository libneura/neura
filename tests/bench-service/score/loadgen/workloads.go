// Request corpora and independent response oracles for the workloads of
// docs/design/NVMMulticoreScheduler.md 14.5. The expected values follow the
// Python contracts in the parent directory; no server code is shared.
package main

import (
	"bytes"
	"crypto/hmac"
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"fmt"
	"os"
	"strconv"
	"strings"
)

// kind describes the request just built and what a correct answer is.
type kind struct {
	status   int // expected status
	expect   []byte
	identity bool // W1: body carries the query, peer and a unique id
	n        int64
	media    string
	chal     string
	blocks   int // >0: chunked stream of that many 4 KiB blocks
	paced    bool
	fresh    bool // one connection per request
	rcvbuf   int
	class    int  // 0, or 1 fast / 2 paced reader
	write    bool // W7: a 201 is a confirmed commit
}

const challenge = `W8 realm="synthetic"`

var (
	digestCases [4096]struct{ request, expect []byte }
	keys        = map[string][]byte{}
)

func initDigest(host string) {
	for slot := range digestCases {
		// tests/bench-service/digest_contract.py
		state := uint32(slot) ^ 0x6FB51A19
		values := []uint32{0, 999999999}
		for index := 0; index < 62+slot%64; index++ {
			state = 1664525*state + 1013904223
			mod := uint32(10)
			for i := 0; i < index%9; i++ {
				mod *= 10
			}
			values = append(values, state%mod)
		}
		var body, packed []byte
		for _, v := range values {
			body = strconv.AppendUint(body, uint64(v), 10)
			body = append(body, '\n')
			packed = binary.BigEndian.AppendUint32(packed, v)
		}
		sum := sha256.Sum256(packed)
		req := fmt.Appendf(nil, "POST /digest HTTP/1.1\r\nHost: %s\r\nContent-Type: text/plain\r\nContent-Length: %d\r\n\r\n", host, len(body))
		digestCases[slot].request = append(req, body...)
		digestCases[slot].expect = fmt.Appendf(nil, `{"count":%d,"sha256":"%s"}`, len(values), hex.EncodeToString(sum[:]))
	}
}

func readKeys(path string) error {
	data, err := os.ReadFile(path)
	if err != nil {
		return err
	}
	for _, line := range strings.Fields(string(data)) {
		name, value, ok := strings.Cut(line, "=")
		raw, err := hex.DecodeString(value)
		if !ok || err != nil || len(raw) != 32 {
			return fmt.Errorf("invalid synthetic key file")
		}
		keys[strings.TrimPrefix(name, "w8.")] = raw
	}
	if len(keys) != 3 {
		return fmt.Errorf("invalid synthetic key file")
	}
	return nil
}

func get(dst []byte, host, target string) []byte {
	dst = append(dst, "GET "...)
	dst = append(dst, target...)
	dst = append(dst, " HTTP/1.1\r\nHost: "...)
	dst = append(dst, host...)
	return append(dst, "\r\n\r\n"...)
}

// tests/bench-service/auth_contract.py: of ten slots one is unauthenticated,
// one forbidden and eight allowed.
func (c *client) auth(n int64, k *kind) {
	tenant, other := "alpha", "beta"
	if n%2 != 0 {
		tenant, other = "beta", "alpha"
	}
	principal, decision := tenant, n%10
	if decision == 1 {
		principal = "auditor"
		if n%20 == 1 {
			principal = other
		}
	}
	id := strconv.FormatInt(n, 10)
	mac := hmac.New(sha256.New, keys[principal])
	mac.Write([]byte("w8-v1\nGET\n/private\n" + id + "\n" + principal))
	tag := hex.EncodeToString(mac.Sum(nil))
	if decision == 0 {
		last := "a"
		if tag[len(tag)-1] == 'a' {
			last = "b"
		}
		tag = tag[:len(tag)-1] + last
	}
	b := append(c.req[:0], "GET /private?"...)
	b = append(b, id...)
	b = append(b, " HTTP/1.1\r\nHost: "...)
	b = append(b, c.cfg.addr...)
	b = append(b, "\r\nAuthorization: W8 "+principal+"."+tag+"\r\n\r\n"...)
	c.req = b
	k.media = "application/json"
	switch decision {
	case 0:
		k.status, k.chal = 401, challenge
		k.expect = append(c.expect[:0], `{"error":"unauthenticated"}`...)
	case 1:
		k.status = 403
		k.expect = append(c.expect[:0], `{"error":"forbidden"}`...)
	default:
		k.status = 200
		k.expect = fmt.Appendf(c.expect[:0], `{"id":%d,"tenant":"%s","restricted":%d}`, n, tenant, 1+n%997)
	}
}

// build writes request n of the workload into c.req.
func (c *client) build(workload string, n int64, k *kind) {
	host := c.cfg.addr
	*k = kind{status: 200, media: "application/json", n: n}
	switch workload {
	case "w1":
		k.identity = true
		c.req = get(c.req[:0], host, "/info?n="+strconv.FormatInt(n, 10))
	case "w2":
		key := (40503*n + 17*(n/65536) + 7919) % 65536
		c.req = get(c.req[:0], host, "/record?"+strconv.FormatInt(key, 10))
		k.expect = fmt.Appendf(c.expect[:0], `{"id":%d,"points":%d,"balance":%d}`, key, (key*17+3)%100003, key*29-500000)
	case "w3":
		key := n % 1000000
		c.req = get(c.req[:0], host, "/ok?"+strconv.FormatInt(key, 10))
		k.expect = fmt.Appendf(c.expect[:0], `{"key":%d,"values":[%d,%d,%d]}`, key, key*3, key*3+1, key*3+2)
	case "w4":
		d := &digestCases[n%int64(len(digestCases))]
		c.req = append(c.req[:0], d.request...)
		k.expect = d.expect
	case "w7":
		id := c.cfg.idBase + n
		c.req = fmt.Appendf(c.req[:0], "POST /write?%d HTTP/1.1\r\nHost: %s\r\nContent-Length: 0\r\n\r\n", id, host)
		k.status, k.write = 201, true
		k.expect = fmt.Appendf(c.expect[:0], `{"id":%d,"units":%d,"committed":true}`, id, 1+id%997)
	case "w8":
		c.auth(n%100000000, k)
	case "w9":
		c.req = get(c.req[:0], host, "/stream?2048")
		k.media, k.blocks, k.fresh = "application/octet-stream", 2048, true
		k.class = 1
		if n%2 == 1 {
			k.class, k.paced, k.rcvbuf = 2, true, 16384
		}
	case "w10":
		// tests/bench-service/w10/README.md: of twenty arrivals seven light,
		// five authenticated, four digests, three fan-outs and one stream.
		group, pos := n/20, n%20
		switch {
		case pos < 7:
			c.build("w1", n%1000000000, k)
		case pos < 12:
			c.build("w8", group*5+pos-7, k)
		case pos < 16:
			c.build("w4", group*4+pos-12, k)
		case pos < 19:
			c.build("w3", group*3+pos-16, k)
		default:
			c.req = get(c.req[:0], host, "/stream?32")
			*k = kind{status: 200, media: "application/octet-stream", blocks: 32, n: n, paced: group%2 == 1}
		}
	}
}

// verify reports whether the response is the correct answer to k.
func (c *client) verify(k *kind, r *response) (bool, [2]uint64) {
	var id [2]uint64
	if r.status != k.status || string(r.mediaType) != k.media {
		return false, id
	}
	if k.blocks > 0 {
		return !r.streamBad && r.streamLen == int64(k.blocks)*blockBytes, id
	}
	if k.identity {
		return c.identity(k.n)
	}
	if k.chal != "" && string(r.challenge) != k.chal {
		return false, id
	}
	return bytes.Equal(c.body, k.expect), id
}

// identity applies the W1 contract (tests/bench-service/w1.py) to the
// canonical byte layout both services emit.
func (c *client) identity(n int64) (bool, [2]uint64) {
	var id [2]uint64
	e := fmt.Appendf(c.expect[:0], `{"method":"GET","query":"n=%d","client":"%s","id":"`, n, c.local)
	c.expect = e
	b := c.body
	if len(b) != len(e)+27 || !bytes.HasPrefix(b, e) || b[len(e)+16] != '-' || string(b[len(b)-2:]) != `"}` {
		return false, id
	}
	x, err1 := strconv.ParseUint(string(b[len(e):len(e)+16]), 16, 64)
	y, err2 := strconv.ParseUint(string(b[len(e)+17:len(e)+25]), 16, 64)
	id[0], id[1] = x, y
	return err1 == nil && err2 == nil, id
}
