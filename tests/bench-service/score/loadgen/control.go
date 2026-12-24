package main

import (
	"bytes"
	"encoding/binary"
	"encoding/hex"
	"fmt"
	"net"
	"os"
	"os/signal"
	"runtime"
	"strconv"
	"sync"
	"sync/atomic"
	"syscall"
	"time"
)

// faults are delays the control server adds on purpose, to check that the
// generator reports them as they can be calculated.
type faults struct {
	every             int64         // of a lane's requests, delay each every-th
	delay             time.Duration // by this much
	pause, pauseEvery time.Duration // stand still for pause at the start of every pauseEvery
}

// control is a W1- and W9-conformant server that does nothing: one loop per CPU, so
// that what the generator measures against it is the generator, the kernel and
// the machine. It sleeps between requests as a service does; spinning, it would
// leave no CPU to the rest of the machine, which then interrupts the generator.
// On SIGTERM it prints its own counts.
func control(addr string, f faults) error {
	ln, err := net.Listen("tcp4", addr)
	if err != nil {
		return err
	}
	cpus := parseCPUList(allowedCPUs())
	lanes := make([]*answerer, runtime.NumCPU())
	for i := range lanes {
		ep, err := syscall.EpollCreate1(syscall.EPOLL_CLOEXEC)
		if err != nil {
			return err
		}
		lanes[i] = &answerer{ep: ep, cpu: -1, faults: f, conns: map[int32]*peer{}}
		if len(cpus) >= len(lanes) {
			lanes[i].cpu = cpus[i]
		}
	}
	lf, err := ln.(*net.TCPListener).File()
	if err != nil {
		return err
	}
	lfd := int(lf.Fd())
	syscall.SetNonblock(lfd, true)
	lanes[0].listener = int32(lfd)
	ev := syscall.EpollEvent{Events: syscall.EPOLLIN, Fd: int32(lfd)}
	if err := syscall.EpollCtl(lanes[0].ep, syscall.EPOLL_CTL_ADD, lfd, &ev); err != nil {
		return err
	}
	var stop atomic.Bool
	stopped := make(chan os.Signal, 1)
	signal.Notify(stopped, syscall.SIGTERM, syscall.SIGINT)
	go func() { <-stopped; stop.Store(true) }()
	fmt.Printf("listening on http://%s\nready\n", ln.Addr())
	ownCPUs(len(lanes))
	var wg sync.WaitGroup
	for _, a := range lanes {
		wg.Add(1)
		go func() { defer wg.Done(); a.run(lanes, &stop) }()
	}
	wg.Wait()
	var served, delayed, malformed, abandoned int64
	for _, a := range lanes {
		served, delayed, malformed = served+a.served, delayed+a.delayed, malformed+a.malformed
		abandoned += a.abandoned
	}
	emit([]kv{{"mode", "control"}, {"served", served}, {"delayed", delayed}, {"malformed", malformed}, {"abandoned", abandoned}})
	return nil
}

// streamed is the whole answer to /stream?N, built once per N: chunks of 64 KiB
// with the numbered blocks that the oracle of W9 expects.
var streamed sync.Map

func streamAnswer(blocks int) []byte {
	if ready, ok := streamed.Load(blocks); ok {
		return ready.([]byte)
	}
	b := []byte("HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nTransfer-Encoding: chunked\r\n\r\n")
	for first := 0; first < blocks; first += 16 {
		n := min(16, blocks-first)
		b = fmt.Appendf(b, "%x\r\n", n*blockBytes)
		for i := first; i < first+n; i++ {
			b = binary.BigEndian.AppendUint32(b, uint32(i))
			b = append(b, blockTail[4:]...)
		}
		b = append(b, "\r\n"...)
	}
	b = append(b, "0\r\n\r\n"...)
	streamed.Store(blocks, b)
	return b
}

type peer struct {
	fd    int
	name  string
	in    []byte
	query []byte
	due   int64  // of a delayed answer
	rest  []byte // of a stream, not yet accepted by the socket
}

type answerer struct {
	faults
	ep, cpu                    int
	listener                   int32
	mu                         sync.Mutex // conns is filled by the accepting lane
	conns                      map[int32]*peer
	late                       []*peer // delayed answers in order
	seen                       int64
	served, delayed, malformed int64
	abandoned                  int64 // the client had gone before its answer
	out                        []byte
}

var accepted, answerID atomic.Uint32

func (a *answerer) run(lanes []*answerer, stop *atomic.Bool) {
	if a.cpu >= 0 {
		pinThread(a.cpu)
	}
	events := make([]syscall.EpollEvent, 64)
	pauseAt := never
	if a.pause > 0 {
		pauseAt = mono()/int64(a.pauseEvery)*int64(a.pauseEvery) + int64(a.pauseEvery)
	}
	for !stop.Load() {
		now := mono()
		if now >= pauseAt {
			for mono() < pauseAt+int64(a.pause) {
			}
			pauseAt += int64(a.pauseEvery)
		}
		for len(a.late) > 0 && mono() >= a.late[0].due {
			a.answer(a.late[0])
			a.late = a.late[1:]
		}
		wake := min(pauseAt, now+100e6) // to see stop
		if len(a.late) > 0 {
			wake = min(wake, a.late[0].due)
		}
		n, e := awaitEvents(a.ep, events, wake-mono())
		if e != 0 {
			continue
		}
		for _, ev := range events[:n] {
			if ev.Fd == a.listener && a.listener != 0 {
				a.accept(lanes)
				continue
			}
			a.mu.Lock()
			p := a.conns[ev.Fd]
			a.mu.Unlock()
			if ev.Events&syscall.EPOLLOUT != 0 {
				a.push(p)
			}
			if ev.Events&^syscall.EPOLLOUT != 0 && p.fd >= 0 {
				a.receive(p)
			}
		}
	}
}

func (a *answerer) accept(lanes []*answerer) {
	fd, from, err := syscall.Accept4(int(a.listener), syscall.SOCK_NONBLOCK|syscall.SOCK_CLOEXEC)
	if err != nil {
		return
	}
	syscall.SetsockoptInt(fd, syscall.IPPROTO_TCP, syscall.TCP_NODELAY, 1)
	p := &peer{fd: fd, in: make([]byte, 0, 8192)}
	if v4, ok := from.(*syscall.SockaddrInet4); ok {
		p.name = net.IP(v4.Addr[:]).String()
	}
	owner := lanes[int(accepted.Add(1)-1)%len(lanes)]
	owner.mu.Lock()
	owner.conns[int32(fd)] = p
	owner.mu.Unlock()
	ev := syscall.EpollEvent{Events: syscall.EPOLLIN, Fd: int32(fd)}
	syscall.EpollCtl(owner.ep, syscall.EPOLL_CTL_ADD, fd, &ev)
}

// push sends what the socket takes of a stream and waits for room for the rest.
func (a *answerer) push(p *peer) {
	waited := len(p.rest) > 0
	for len(p.rest) > 0 {
		n, e := rawIO(syscall.SYS_SENDTO, p.fd, p.rest, syscall.MSG_NOSIGNAL|syscall.MSG_DONTWAIT)
		if e == syscall.EINTR {
			continue
		}
		if e == syscall.EAGAIN {
			break
		}
		if e != 0 { // the client went away; its close is an event of its own
			p.rest = nil
			a.abandoned++
			break
		}
		if p.rest = p.rest[n:]; len(p.rest) == 0 {
			a.served++
		}
	}
	want := uint32(syscall.EPOLLIN)
	if len(p.rest) > 0 {
		want |= syscall.EPOLLOUT
	}
	if waited {
		ev := syscall.EpollEvent{Events: want, Fd: int32(p.fd)}
		syscall.EpollCtl(a.ep, syscall.EPOLL_CTL_MOD, p.fd, &ev)
	}
}

func (a *answerer) receive(p *peer) {
	have := len(p.in)
	n, e := rawIO(syscall.SYS_RECVFROM, p.fd, p.in[have:cap(p.in)], syscall.MSG_DONTWAIT)
	if e == syscall.EAGAIN || e == syscall.EINTR {
		return
	}
	if e != 0 || n <= 0 {
		a.mu.Lock()
		delete(a.conns, int32(p.fd))
		a.mu.Unlock()
		syscall.Close(p.fd)
		p.fd = -1 // a delayed answer to it is dropped
		return
	}
	p.in = p.in[:have+n]
	if !bytes.HasSuffix(p.in, []byte("\r\n\r\n")) {
		return
	}
	target, _, _ := bytes.Cut(p.in, []byte(" HTTP/1.1\r\n"))
	_, query, found := bytes.Cut(target, []byte("?"))
	if !found {
		a.malformed++
	}
	p.query = append(p.query[:0], query...)
	streaming := bytes.HasPrefix(p.in, []byte("GET /stream?"))
	p.in = p.in[:0]
	if streaming {
		if blocks, err := strconv.Atoi(string(p.query)); err == nil && blocks > 0 && blocks <= 2048 {
			p.rest = streamAnswer(blocks)
			a.push(p)
			return
		}
		a.malformed++
	}
	if a.seen++; a.every > 0 && a.seen%a.every == 0 {
		a.delayed++
		p.due = mono() + int64(a.delay)
		a.late = append(a.late, p)
		return
	}
	a.answer(p)
}

func (a *answerer) answer(p *peer) {
	if p.fd < 0 {
		a.abandoned++
		return
	}
	const head, mid, id = `{"method":"GET","query":"`, `","client":"`, `","id":"0123456789abcdef-`
	size := len(head) + len(p.query) + len(mid) + len(p.name) + len(id) + 8 + 2
	b := append(a.out[:0], "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: "...)
	b = strconv.AppendInt(b, int64(size), 10)
	b = append(b, "\r\n\r\n"...)
	b = append(append(b, head...), p.query...)
	b = append(append(b, mid...), p.name...)
	b = append(b, id...)
	var number [4]byte
	binary.BigEndian.PutUint32(number[:], answerID.Add(1))
	b = hex.AppendEncode(b, number[:])
	a.out = append(b, `"}`...)
	a.served++
	rawIO(syscall.SYS_SENDTO, p.fd, a.out, syscall.MSG_NOSIGNAL|syscall.MSG_DONTWAIT)
}
