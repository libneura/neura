package main

import (
	"bufio"
	"bytes"
	"encoding/binary"
	"encoding/hex"
	"fmt"
	"net"
	"strconv"
	"sync/atomic"
	"time"
)

// lines reads one request head and returns the request target.
func requestTarget(br *bufio.Reader) ([]byte, error) {
	line, err := br.ReadSlice('\n')
	if err != nil {
		return nil, err
	}
	fields := bytes.Fields(line)
	var target []byte
	if len(fields) >= 2 {
		target = append(target, fields[1]...)
	}
	for {
		h, err := br.ReadSlice('\n')
		if err != nil {
			return nil, err
		}
		if len(h) <= 2 {
			return target, nil
		}
	}
}

// control is a minimal W1-conformant server for calibrating the generator.
func control(addr string) error {
	ln, err := net.Listen("tcp", addr)
	if err != nil {
		return err
	}
	var counter atomic.Uint32
	fmt.Printf("listening on http://%s\nready\n", ln.Addr())
	for {
		conn, err := ln.Accept()
		if err != nil {
			return err
		}
		go func() {
			defer conn.Close()
			peer, _, _ := net.SplitHostPort(conn.RemoteAddr().String())
			br := bufio.NewReaderSize(conn, 8192)
			var out, body []byte
			for {
				target, err := requestTarget(br)
				if err != nil {
					return
				}
				_, query, _ := bytes.Cut(target, []byte("?"))
				var idb [4]byte
				binary.BigEndian.PutUint32(idb[:], counter.Add(1))
				body = fmt.Appendf(body[:0], `{"method":"GET","query":"%s","client":"%s","id":"0123456789abcdef-%s"}`,
					query, peer, hex.EncodeToString(idb[:]))
				out = append(out[:0], "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: "...)
				out = strconv.AppendInt(out, int64(len(body)), 10)
				out = append(out, "\r\n\r\n"...)
				out = append(out, body...)
				if _, err := conn.Write(out); err != nil {
					return
				}
			}
		}()
	}
}

// origins serves the three W3 downstream services: branch b of /ok?key answers
// key*3+b after 2(b+1) ms and closes the connection. At most 1024 requests are
// active per origin; further connections wait.
func origins() error {
	var ports []any
	for branch := 0; branch < 3; branch++ {
		ln, err := net.Listen("tcp", "127.0.0.1:0")
		if err != nil {
			return err
		}
		ports = append(ports, ln.Addr().(*net.TCPAddr).Port)
		slots := make(chan struct{}, 1024)
		go func() {
			for {
				slots <- struct{}{}
				conn, err := ln.Accept()
				if err != nil {
					<-slots
					continue
				}
				go func() {
					defer func() { conn.Close(); <-slots }()
					conn.SetDeadline(time.Now().Add(2 * time.Second))
					target, err := requestTarget(bufio.NewReaderSize(conn, 1024))
					if err != nil {
						return
					}
					path, raw, _ := bytes.Cut(target, []byte("?"))
					key, ok := parseInt(raw, 10)
					status, body := "200 OK", ""
					switch mode := string(path); {
					case !ok:
						status, body = "400 Bad Request", "invalid"
					case (mode == "/slow" || mode == "/mixed") && branch == 2:
						time.Sleep(500 * time.Millisecond)
						body = strconv.FormatInt(key*3+int64(branch), 10)
					case (mode == "/fail" || mode == "/mixed") && branch == 1:
						status, body = "503 Service Unavailable", "unavailable"
					case mode == "/corrupt" && branch == 0:
						body = "incorrect"
					default:
						time.Sleep(time.Duration(branch+1) * 2 * time.Millisecond)
						body = strconv.FormatInt(key*3+int64(branch), 10)
					}
					fmt.Fprintf(conn, "HTTP/1.1 %s\r\nContent-Type: text/plain\r\nContent-Length: %d\r\nConnection: close\r\n\r\n%s",
						status, len(body), body)
				}()
			}
		}()
	}
	fmt.Println(ports...)
	select {}
}
