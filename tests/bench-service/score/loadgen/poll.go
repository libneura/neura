// The polling engine: one goroutine per CPU owns a share of the connections
// and does everything for them in one loop: send what is due, ask epoll which
// answers have arrived, stamp, check and count them. Nothing has to be woken
// or scheduled between a due time and its send, or between the arrival of an
// answer and its time stamp. Request builder, parser, checks and accounting
// are the ones of the goroutine-per-connection engine.
//
// The system calls are raw, so that the Go scheduler does not hand the CPU to
// another thread around them, and the collector is off below a memory limit.
package main

import (
	"errors"
	"io"
	"net"
	"runtime"
	"runtime/debug"
	"strconv"
	"sync"
	"syscall"
	"unsafe"
)

// schedule is the arrival plan of an open loop: the warmup and every phase as
// runs of slots with consecutive numbers.
type schedule struct {
	parts []part
	total int64
}

type part struct {
	first, count, start int64
	rate                float64
	index               int // phase, -1 for the warmup
}

func (p *part) due(i int64) int64 { return p.start + int64(float64(i)*1e9/p.rate) }

func newSchedule(cfg *config) *schedule {
	s := &schedule{}
	add := func(rate float64, start, end int64, index int) {
		p := part{first: s.total, start: start, rate: rate, index: index}
		p.count = max(0, int64(float64(end-start)*rate/1e9)-2)
		for p.due(p.count) < end {
			p.count++
		}
		s.parts = append(s.parts, p)
		s.total += p.count
	}
	add(cfg.phases[0].rate, cfg.start, cfg.wStart, -1)
	for i, ph := range cfg.phases {
		add(ph.rate, ph.start, ph.end, i)
	}
	return s
}

func (s *schedule) at(n int64) slot {
	i := 0
	for n >= s.parts[i].first+s.parts[i].count {
		i++
	}
	p := &s.parts[i]
	return slot{n, p.due(n - p.first), p.index}
}

type linkState uint8

const (
	linkDown    linkState = iota // no connection; the next slot opens one
	linkIdle                     // connected, nothing outstanding
	linkDialing                  // connect in progress for the current slot
	linkBusy                     // request sent, answer outstanding
	linkResting                  // a connect failed: no new attempt before giveUp
)

// link is one connection of the polling engine.
type link struct {
	c      *client
	index  int32 // in the lane
	fd     int
	state  linkState
	broken bool   // closed, or spoken out of turn, by the service
	in     []byte // received, not yet a complete answer
	k      kind
	slot   slot
	next   int64 // open loop, -assign fixed: number of the next slot of this connection
	giveUp int64
}

// lane is the loop of one CPU.
type lane struct {
	cfg      *config
	id, cpu  int
	tid      uintptr
	ep       int
	links    []*link
	plan     *schedule // nil: closed loop
	left     int64     // slots, or closed-loop connections, not finished
	next     int64     // the lane's first slot that has not been given to a connection
	due      int64     // when it is due
	idle     []*link   // -assign free: ring of the usable connections, the longest unused first
	idleAt   int       // where the ring begins
	idleN    int       // how many there are
	events   []syscall.EpollEvent
	sockaddr syscall.SockaddrInet4
	sleepy   bool  // sleep until something is due instead of polling
	lastLook int64 // when the previous look for answers began
	rcv      memory
	read     hist  // answer stamped - previous look: bounds how late it was read
	turns    hist  // length of one turn of the loop
	busy     int64 // ns of the turns that had something to do
	did      bool
	err      error
	atStart  func() // called at startAt, during the warmup
	startAt  int64
}

// memory feeds received bytes to the client's parser; its EOF means "more to come".
type memory struct{ b []byte }

func (m *memory) Read(p []byte) (int, error) {
	if len(m.b) == 0 {
		return 0, io.EOF
	}
	n := copy(p, m.b)
	m.b = m.b[n:]
	return n, nil
}

func rawIO(call uintptr, fd int, b []byte, flags uintptr) (int, syscall.Errno) {
	n, _, e := syscall.RawSyscall6(call, uintptr(fd), uintptr(unsafe.Pointer(unsafe.SliceData(b))), uintptr(len(b)), flags, 0, 0)
	return int(n), e
}

func (l *lane) watch(op int, k *link, events uint32) {
	ev := syscall.EpollEvent{Events: events, Fd: k.index} // our index, not the descriptor
	if err := syscall.EpollCtl(l.ep, op, k.fd, &ev); err != nil && l.err == nil {
		l.err = err
	}
}

// drop closes the connection, which also takes it out of the epoll set.
func (l *lane) drop(k *link) {
	if k.state != linkDown && k.state != linkResting {
		syscall.Close(k.fd)
	}
	k.state, k.broken, k.in = linkDown, false, k.in[:0]
}

// finish leaves the counted slot behind.
func (l *lane) finish(k *link) {
	if l.plan != nil {
		l.left--
	}
}

func (l *lane) fail(k *link, res outcome, end int64) {
	l.drop(k)
	k.c.account(&k.k, &response{}, res, k.slot.due, end, k.slot.index)
	l.finish(k)
}

// refused fails the slot and holds the next attempt back for a millisecond.
func (l *lane) refused(k *link, now int64) {
	l.fail(k, resError, now)
	k.state, k.giveUp = linkResting, now+1e6
}

func (l *lane) dial(k *link, now int64) {
	fd, err := syscall.Socket(syscall.AF_INET, syscall.SOCK_STREAM|syscall.SOCK_NONBLOCK|syscall.SOCK_CLOEXEC, 0)
	if err != nil {
		l.refused(k, now)
		return
	}
	syscall.SetsockoptInt(fd, syscall.IPPROTO_TCP, syscall.TCP_NODELAY, 1)
	if err = syscall.Connect(fd, &l.sockaddr); err != nil && err != syscall.EINPROGRESS {
		syscall.Close(fd)
		l.refused(k, now)
		return
	}
	k.fd, k.state, k.giveUp = fd, linkDialing, now+1e9 // the other engine's dial timeout
	l.watch(syscall.EPOLL_CTL_ADD, k, syscall.EPOLLOUT)
}

func (l *lane) connected(k *link) {
	if code, err := syscall.GetsockoptInt(k.fd, syscall.SOL_SOCKET, syscall.SO_ERROR); err != nil || code != 0 {
		l.refused(k, mono())
		return
	}
	l.watch(syscall.EPOLL_CTL_MOD, k, syscall.EPOLLIN)
	l.send(k)
	l.freed(k, mono())
}

func (l *lane) send(k *link) {
	k.in, k.state = k.in[:0], linkBusy
	k.giveUp = mono() + int64(l.cfg.timeout)
	n, e := rawIO(syscall.SYS_SENDTO, k.fd, k.c.req, syscall.MSG_NOSIGNAL|syscall.MSG_DONTWAIT)
	if k.broken || e != 0 || n != len(k.c.req) {
		l.fail(k, resError, mono())
	}
}

// freed gives a connection that can be used again to the slots that wait.
func (l *lane) freed(k *link, now int64) {
	if l.plan == nil || !l.cfg.free {
		l.begin(k, now)
	} else if k.state == linkIdle || k.state == linkDown {
		l.park(k)
		l.serve(now)
	}
}

// serve gives the due slots, in order, to the connections that are free.
func (l *lane) serve(now int64) {
	for l.due <= now && l.idleN > 0 {
		k := l.idle[l.idleAt]
		l.idleAt = (l.idleAt + 1) % len(l.idle)
		l.idleN--
		l.begin(k, now)
	}
}

// park puts a usable connection behind the others that wait for a slot.
func (l *lane) park(k *link) {
	l.idle[(l.idleAt+l.idleN)%len(l.idle)] = k
	l.idleN++
}

// advance moves to the lane's next slot.
func (l *lane) advance() {
	conns := int64(l.cfg.conns)
	for l.next++; l.next < l.plan.total && int(l.next%conns)%l.cfg.lanes != l.id; l.next++ {
	}
	if l.due = never; l.next < l.plan.total {
		l.due = l.plan.at(l.next).due
	}
}

// begin gives a free connection its next slot if one is due. Slots whose
// deadline has passed are counted and skipped.
func (l *lane) begin(k *link, now int64) {
	for k.state == linkIdle || k.state == linkDown {
		if l.plan == nil {
			if now >= l.cfg.wEnd {
				l.drop(k)
				l.left--
				return
			}
			k.slot = slot{seq.Add(1) - 1, now, -1}
			if now >= l.cfg.wStart {
				k.slot.index = 0
			}
		} else if l.cfg.free {
			if l.due > now {
				l.park(k)
				return
			}
			k.slot = l.plan.at(l.next)
			l.advance()
		} else {
			if k.next >= l.plan.total {
				return
			}
			if k.slot = l.plan.at(k.next); k.slot.due > now {
				return
			}
			k.next += int64(l.cfg.conns)
		}
		l.did = true
		k.c.build(l.cfg.workload, k.slot.n, &k.k)
		now = mono()
		if l.plan != nil && !k.c.dispatch(k.slot, now) {
			l.finish(k)
			continue
		}
		if k.state == linkDown {
			l.dial(k, now)
		} else {
			l.send(k)
		}
		now = mono()
	}
}

// receive takes what has arrived on a connection. An answer is stamped when
// its last byte has been read, before it is parsed and checked.
func (l *lane) receive(k *link) {
	have := len(k.in)
	if cap(k.in)-have < 4096 {
		k.in = append(make([]byte, 0, 2*cap(k.in)+16<<10), k.in...)
	}
	n, e := rawIO(syscall.SYS_RECVFROM, k.fd, k.in[have:cap(k.in)], syscall.MSG_DONTWAIT)
	end := mono()
	if e == syscall.EAGAIN || e == syscall.EINTR {
		return
	}
	l.did = true
	if k.state == linkIdle { // the next slot finds the connection unusable
		l.spoil(k)
		return
	}
	if e != 0 || n <= 0 {
		l.fail(k, resError, end)
		l.freed(k, mono())
		return
	}
	k.in = k.in[:have+n]
	var resp response
	c := k.c
	l.rcv.b = k.in
	c.br.Reset(&l.rcv)
	err := c.readResponse(&k.k, &resp)
	if (errors.Is(err, io.EOF) || errors.Is(err, io.ErrUnexpectedEOF)) && len(k.in) <= maxBody+64<<10 {
		return // incomplete: the rest is still to come
	}
	if err != nil {
		l.fail(k, resError, end)
		l.freed(k, mono())
		return
	}
	if k.slot.index >= 0 {
		l.read.add(end - l.lastLook)
	}
	k.state = linkIdle
	if resp.close {
		l.drop(k)
	} else if c.br.Buffered() > 0 || len(l.rcv.b) > 0 { // bytes nobody asked for
		l.spoil(k)
	}
	c.account(&k.k, &resp, resOK, k.slot.due, end, k.slot.index)
	l.finish(k)
	l.freed(k, mono())
}

// spoil marks an idle connection that the service closed or misused: the next
// slot fails on it, as it would for a client that notices when it writes.
func (l *lane) spoil(k *link) {
	k.broken = true
	syscall.EpollCtl(l.ep, syscall.EPOLL_CTL_DEL, k.fd, nil)
}

// pin keeps the lane on its CPU: the runtime may move it to another thread.
func (l *lane) pin() {
	tid, _, _ := syscall.RawSyscall(syscall.SYS_GETTID, 0, 0, 0)
	if tid == l.tid || l.cpu < 0 {
		return
	}
	l.tid = tid
	pinThread(l.cpu)
}

func pinThread(cpu int) {
	var set [16]uint64
	set[cpu/64] = 1 << (cpu % 64)
	syscall.RawSyscall(syscall.SYS_SCHED_SETAFFINITY, 0, unsafe.Sizeof(set), uintptr(unsafe.Pointer(&set)))
}

// expire fails what has waited too long; it runs about once a millisecond.
func (l *lane) expire(now int64) {
	for _, k := range l.links {
		if k.giveUp > now {
			continue
		}
		switch k.state {
		case linkBusy:
			l.fail(k, resTimeout, now)
		case linkDialing:
			l.fail(k, resError, now)
		case linkResting:
			k.state = linkDown
		default:
			continue
		}
		l.freed(k, now)
	}
}

const never = int64(1) << 62

func (l *lane) run() {
	cfg, conns := l.cfg, int64(l.cfg.conns)
	l.next, l.due = -1, never
	l.left = int64(len(l.links))
	if l.plan != nil {
		l.left = 0
		for _, k := range l.links {
			l.left += max(0, l.plan.total-k.next+conns-1) / conns
		}
		l.advance()
		if cfg.free {
			l.idle, l.idleN = append([]*link(nil), l.links...), len(l.links)
		}
	}
	l.pin()
	if l.atStart != nil && l.startAt <= cfg.start { // no warmup to hide it in
		l.atStart()
		l.atStart = nil
	}
	for mono() < cfg.start {
	}
	if l.plan == nil {
		for _, k := range l.links {
			l.begin(k, mono())
		}
	}
	last, check := mono(), int64(0)
	l.lastLook = last
	for l.left > 0 && l.err == nil {
		now := mono()
		if last >= cfg.wStart && last < cfg.wEnd {
			l.turns.add(now - last)
			if l.did {
				l.busy += now - last
			}
		}
		last, l.did = now, false
		if l.atStart != nil && now >= l.startAt {
			l.atStart()
			l.atStart = nil
		}
		if now >= check {
			l.pin()
			l.expire(now)
			check = now + 1e6
		}
		for l.due <= now {
			if cfg.free {
				if l.idleN == 0 { // the next connection that is free takes it
					break
				}
				l.serve(now)
			} else { // a connection that is still busy takes its slot when it is free
				l.begin(l.links[int(l.next%conns)/cfg.lanes], now)
				l.advance()
			}
			now = mono()
		}
		wake := check
		if l.due > now { // else no connection is free, and only an answer helps
			wake = min(l.due, check)
		}
		look := mono()
		for _, ev := range l.events[:l.poll(wake-look)] {
			switch k := l.links[ev.Fd]; k.state {
			case linkDialing:
				l.connected(k)
			case linkBusy, linkIdle:
				l.receive(k)
			}
		}
		l.lastLook = look
	}
	for _, k := range l.links {
		l.drop(k)
	}
}

// poll returns the number of ready connections, at once or, for a sleepy
// lane, after at most wait ns.
func (l *lane) poll(wait int64) int {
	if !l.sleepy {
		wait = 0
	}
	n, e := awaitEvents(l.ep, l.events, wait)
	if e != 0 {
		if e != syscall.EINTR && l.err == nil {
			l.err = e
		}
		return 0
	}
	return n
}

// awaitEvents is epoll_wait with a limit in ns; it only looks if that is too
// short to be worth a sleep.
func awaitEvents(ep int, events []syscall.EpollEvent, wait int64) (int, syscall.Errno) {
	const epollPwait2 = 441
	var limit syscall.Timespec
	if wait > 2000 {
		limit = syscall.NsecToTimespec(wait)
	}
	n, _, e := syscall.RawSyscall6(epollPwait2, uintptr(ep), uintptr(unsafe.Pointer(unsafe.SliceData(events))),
		uintptr(len(events)), uintptr(unsafe.Pointer(&limit)), 0, 0)
	return int(n), e
}

// ownCPUs prepares the runtime for n goroutines that never wait: no spare
// scheduler slot whose threads would compete with them, and no collection
// (the live heap is small and the garbage a few tens of bytes per request).
func ownCPUs(n int) {
	debug.SetGCPercent(-1)
	debug.SetMemoryLimit(1 << 30)
	runtime.GOMAXPROCS(n)
}

// runLanes drives the clients to the end of the last phase. One lane reads the
// CPU counters itself: another thread would take its CPU at a time nobody
// chose. Walking /proc takes milliseconds in which that lane sends nothing, so
// it starts cfg.lead early, to be over, and the held-up warmup slots sent,
// before the first counted slot.
func runLanes(cfg *config, clients []*client, cpus []int, atStart func()) ([]*lane, error) {
	addr, err := net.ResolveTCPAddr("tcp4", cfg.addr)
	if err != nil {
		return nil, err
	}
	sa := syscall.SockaddrInet4{Port: addr.Port}
	copy(sa.Addr[:], addr.IP.To4())
	var plan *schedule
	if cfg.open {
		plan = newSchedule(cfg)
	}
	var lanes []*lane
	for i := 0; i < cfg.lanes; i++ {
		l := &lane{cfg: cfg, id: i, cpu: -1, plan: plan, sockaddr: sa, sleepy: cfg.engine == "wait"}
		if len(cpus) >= cfg.lanes {
			l.cpu = cpus[i]
		}
		if l.ep, err = syscall.EpollCreate1(syscall.EPOLL_CLOEXEC); err != nil {
			return nil, err
		}
		lanes = append(lanes, l)
	}
	for i, c := range clients {
		l := lanes[i%cfg.lanes]
		k := &link{c: c, index: int32(len(l.links)), next: int64(i), in: make([]byte, 0, 16<<10), state: linkIdle}
		if k.fd, err = c.release(); err != nil {
			return nil, err
		}
		l.links = append(l.links, k)
		l.watch(syscall.EPOLL_CTL_ADD, k, syscall.EPOLLIN)
		c.st = l.links[0].c.st // one set of counters per lane: fewer pages to touch
	}
	lanes[0].atStart = atStart
	lanes[0].startAt = cfg.wStart - cfg.lead
	ownCPUs(cfg.lanes)
	var wg sync.WaitGroup
	for _, l := range lanes {
		l.events = make([]syscall.EpollEvent, len(l.links)+1)
		l.read.touch()
		l.turns.touch()
		wg.Add(1)
		go func() { defer wg.Done(); l.run() }()
	}
	wg.Wait()
	for _, l := range lanes {
		if l.err != nil {
			return nil, errors.New("lane " + strconv.Itoa(l.id) + ": " + l.err.Error())
		}
	}
	return lanes, nil
}

// release takes the connected socket away from the Go runtime's poller.
func (c *client) release() (int, error) {
	f, err := c.conn.(*net.TCPConn).File()
	if err != nil {
		return -1, err
	}
	defer f.Close()
	fd, err := syscall.Dup(int(f.Fd()))
	if err != nil {
		return -1, err
	}
	c.drop()
	return fd, syscall.SetNonblock(fd, true)
}
