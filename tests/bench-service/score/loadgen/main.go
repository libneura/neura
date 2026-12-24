// scoreload generates HTTP/1.1 load for the W1-W10 comparison and checks every
// response (standard library only).
//
// Closed loop (rate 0): every connection sends its next request as soon as the
// previous response is read; latency runs from the send. Open loop (rate R):
// slot n of a phase is due at n/R seconds after the phase start; latency runs
// from the due time, so a slow server cannot hide behind a waiting generator.
// -assign says which connection takes it: "free", the one unused for longest, or
// the next to become free when all are busy; "fixed", connection n % conns, for
// which the slot waits even while others are idle. A request unanswered at
// due+timeout counts as failed. Only arrivals inside the phases (after the
// warmup) are counted.
package main

import (
	"bytes"
	"encoding/json"
	"flag"
	"fmt"
	"os"
	"runtime"
	"slices"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"
	"unsafe"
)

var origin = time.Now()

// mono is nanoseconds since process start on the monotonic clock.
func mono() int64 { return int64(time.Since(origin)) }

type phase struct {
	rate       float64
	duration   time.Duration
	start, end int64 // mono ns
	first      int64 // first slot number
}

type config struct {
	addr       string
	workload   string
	conns      int
	warmup     time.Duration
	timeout    time.Duration
	phases     []*phase
	open       bool
	idBase     int64
	servicePID int
	depPIDs    []int
	quantum    time.Duration
	engine     string
	lanes      int
	free       bool  // -assign free
	lead       int64 // ns before the window at which a lane reads the CPU counters

	start, wStart, wEnd int64
}

type stats struct {
	sent, completed, ok, rejected, errors, timeouts, expired, overflow, incorrect, late int64
	statuses                                                                            map[int]int64
	lat                                                                                 hist
	disp                                                                                hist // the generator's own delay
	wait                                                                                hist // due, but the connection was busy
	class                                                                               [3]struct {
		sent, ok  int64
		lat, ttfb hist
	}
}

func newStats() *stats {
	s := &stats{statuses: map[int]int64{}}
	for _, h := range []*hist{&s.lat, &s.disp, &s.wait} {
		h.touch()
	}
	return s
}

func (s *stats) merge(o *stats) {
	s.sent += o.sent
	s.completed += o.completed
	s.ok += o.ok
	s.rejected += o.rejected
	s.errors += o.errors
	s.timeouts += o.timeouts
	s.expired += o.expired
	s.overflow += o.overflow
	s.incorrect += o.incorrect
	s.late += o.late
	for k, v := range o.statuses {
		s.statuses[k] += v
	}
	s.lat.merge(&o.lat)
	s.disp.merge(&o.disp)
	s.wait.merge(&o.wait)
	for i := range s.class {
		s.class[i].sent += o.class[i].sent
		s.class[i].ok += o.class[i].ok
		s.class[i].lat.merge(&o.class[i].lat)
		s.class[i].ttfb.merge(&o.class[i].ttfb)
	}
}

// Commit accounting for W7 covers warmup too: it is reconciled with the rows.
type tally struct{ confirmed, uncertain int64 }

var seq atomic.Int64

// exchange sends request n and accounts it; index < 0 marks warmup.
func (c *client) exchange(n int64, due int64, index int) {
	cfg := c.cfg
	var k kind
	c.build(cfg.workload, n, &k)
	// The socket deadline runs from the send: a slot sent late is counted as
	// late from its due time below, without losing the connection.
	resp, res := c.roundTrip(&k, time.Now().Add(cfg.timeout))
	c.account(&k, &resp, res, due, mono(), index)
}

// account checks the answer to a slot and counts it; index < 0 marks warmup.
func (c *client) account(k *kind, resp *response, res outcome, due, end int64, index int) {
	good := false
	if res == resOK {
		var id [2]uint64
		if good, id = c.verify(k, resp); good && k.identity {
			// Compared after the run, the warmup's included. A server that counts in
			// either part of its ids never gives two of them the same sum.
			c.ids = append(c.ids, id[0]+id[1]*0x9e3779b97f4a7c15)
		}
	}
	if k.write {
		if res == resOK && resp.status == 201 {
			c.tot.confirmed++
		} else if res != resOK {
			c.tot.uncertain++
		}
	}
	c.freeAt = end
	if index < 0 {
		return
	}
	cfg, st := c.cfg, c.st[index]
	st.sent++
	st.lat.add(end - due)
	cl := &st.class[k.class]
	cl.sent++
	cl.lat.add(end - due)
	switch res {
	case resTimeout:
		st.timeouts++
		cl.ttfb.add(int64(cfg.timeout))
		return
	case resError:
		st.errors++
		cl.ttfb.add(int64(cfg.timeout))
		return
	}
	st.completed++
	st.statuses[resp.status]++
	if k.blocks > 0 {
		cl.ttfb.add(resp.firstByte - due)
	}
	if !good {
		if resp.status == 429 || resp.status == 503 {
			st.rejected++
		} else {
			st.incorrect++
		}
		return
	}
	if end-due >= int64(cfg.timeout) {
		st.late++
		return
	}
	st.ok++
	cl.ok++
}

// repeated is how many answers carried an id that another one had.
func repeated(clients []*client) int {
	var all []uint64
	for _, c := range clients {
		all = append(all, c.ids...)
	}
	n := len(all)
	slices.Sort(all)
	return n - len(slices.Compact(all))
}

func closedLoop(c *client) {
	cfg := c.cfg
	for {
		now := mono()
		if now >= cfg.wEnd {
			break
		}
		index := -1
		if now >= cfg.wStart {
			index = 0
		}
		c.exchange(seq.Add(1)-1, now, index)
	}
	c.drop()
}

type slot struct {
	n, due int64
	index  int
}

func openLoop(c *client, slots <-chan slot) {
	for s := range slots {
		if now := mono(); c.dispatch(s, now) {
			c.exchange(s.n, s.due, s.index)
		}
	}
	c.drop()
}

// dispatch counts how late slot s leaves: the time its connection was still
// busy (the service's doing) and the generator's own delay. It reports false
// for a slot whose deadline has passed, which is counted and never sent.
func (c *client) dispatch(s slot, now int64) bool {
	expired := now-s.due >= int64(c.cfg.timeout)
	if s.index >= 0 {
		st := c.st[s.index]
		ready := max(s.due, c.freeAt)
		st.wait.add(ready - s.due)
		st.disp.add(now - ready)
		if expired {
			st.sent++
			st.expired++
			st.lat.add(now - s.due)
			// Which class the slot belonged to is not needed: an expired
			// slot already fails the run.
		}
	}
	return !expired
}

// pacer releases slot n at its due time, to connection n % conns or, with one
// channel for all, to the connection that has waited longest for a slot. It waits
// on a timerfd so that wakeups keep hrtimer precision.
func pacer(cfg *config, chans []chan slot, lost []*stats) {
	fd, _, errno := syscall.RawSyscall(syscall.SYS_TIMERFD_CREATE, 1, 0x800|0x80000, 0)
	if errno != 0 {
		fmt.Fprintln(os.Stderr, "timerfd:", errno)
		os.Exit(1)
	}
	tf := os.NewFile(fd, "timerfd")
	defer tf.Close()
	var buf [8]byte
	var lastWake, n int64
	release := func(due int64, rate float64, index int) {
		wake := max(due, lastWake+int64(cfg.quantum))
		if d := wake - mono(); d > 2000 && due > mono() {
			spec := struct{ interval, value syscall.Timespec }{value: syscall.NsecToTimespec(d)}
			syscall.RawSyscall6(syscall.SYS_TIMERFD_SETTIME, fd, 0, uintptr(unsafe.Pointer(&spec)), 0, 0, 0)
			tf.Read(buf[:])
			lastWake = mono()
		}
		select {
		case chans[n%int64(len(chans))] <- slot{n, due, index}:
		default:
			if index >= 0 {
				lost[index].sent++
				lost[index].overflow++
				lost[index].lat.add(int64(cfg.timeout))
			}
		}
		n++
	}
	all := append([]*phase{{rate: cfg.phases[0].rate, start: cfg.start, end: cfg.wStart}}, cfg.phases...)
	for p, ph := range all {
		for i := int64(0); ; i++ {
			due := ph.start + int64(float64(i)*1e9/ph.rate)
			if due >= ph.end {
				break
			}
			release(due, ph.rate, p-1)
		}
	}
	for _, ch := range chans {
		close(ch)
	}
}

// runClients is the goroutine-per-connection engine.
func runClients(cfg *config, clients []*client, lost []*stats) {
	var wg sync.WaitGroup
	time.Sleep(time.Duration(cfg.start - mono()))
	if !cfg.open {
		for _, c := range clients {
			wg.Add(1)
			go func() { defer wg.Done(); closedLoop(c) }()
		}
	} else {
		top := 0.0
		for _, p := range cfg.phases {
			top = max(top, p.rate)
		}
		chans := make([]chan slot, cfg.conns)
		if cfg.free {
			chans = chans[:1]
		}
		for i := range chans {
			chans[i] = make(chan slot, int(top*(cfg.timeout+time.Second).Seconds())/len(chans)+1024)
		}
		for i, c := range clients {
			wg.Add(1)
			go func() { defer wg.Done(); openLoop(c, chans[i%len(chans)]) }()
		}
		wg.Add(1)
		go func() { defer wg.Done(); pacer(cfg, chans, lost) }()
	}
	wg.Wait()
}

type snapshot struct {
	gen     time.Duration
	busy    int64
	total   int64
	service int64
	dep     int64
	steal   int64 // ms over all CPUs of the machine
	began   int64 // mono ns; reading it all takes milliseconds
	ended   int64
}

func takeSnapshot(cfg *config, cpus []int) snapshot {
	s := snapshot{began: mono(), gen: rusageSelf()}
	s.busy, s.total = cpuTicks(cpus)
	s.steal = stealMillis()
	if cfg.servicePID > 0 {
		s.service = sampleTree(cfg.servicePID).total
	}
	for _, p := range cfg.depPIDs {
		s.dep += sampleTree(p).total
	}
	s.ended = mono()
	return s
}

type kv struct {
	k string
	v any
}

func emit(fields []kv) {
	var b bytes.Buffer
	b.WriteByte('{')
	for i, f := range fields {
		if i > 0 {
			b.WriteByte(',')
		}
		k, _ := json.Marshal(f.k)
		v, err := json.Marshal(f.v)
		if err != nil {
			v = []byte("null")
		}
		b.Write(k)
		b.WriteByte(':')
		b.Write(v)
	}
	b.WriteString("}\n")
	os.Stdout.Write(b.Bytes())
}

func summary(s *stats, seconds float64, rate float64) map[string]any {
	failed := s.sent - s.ok
	m := map[string]any{
		"offered": rate, "sent": s.sent, "ok": s.ok, "ok_per_second": round3(float64(s.ok) / seconds),
		"rejected": s.rejected, "errors": s.errors, "timeouts": s.timeouts, "expired": s.expired,
		"overflow": s.overflow, "incorrect": s.incorrect, "late": s.late, "statuses": s.statuses,
		"p50_ms": s.lat.pct(0.50), "p99_ms": s.lat.pct(0.99), "p999_ms": s.lat.pct(0.999),
		"max_ms": round3(float64(s.lat.max) / 1e6), "failure_fraction": float64(failed) / float64(max(1, s.sent)),
	}
	if rate > 0 {
		m["dispatch_p50_ms"], m["dispatch_p99_ms"] = s.disp.pct(0.50), s.disp.pct(0.99)
		m["dispatch_max_ms"] = round3(float64(s.disp.max) / 1e6)
		m["conn_wait_p99_ms"], m["conn_wait_max_ms"] = s.wait.pct(0.99), round3(float64(s.wait.max)/1e6)
	}
	for i, name := range []string{"", "fast", "paced"} {
		if i > 0 && s.class[i].sent > 0 {
			m[name] = map[string]any{"sent": s.class[i].sent, "ok": s.class[i].ok,
				"p99_ms": s.class[i].lat.pct(0.99), "first_byte_p99_ms": s.class[i].ttfb.pct(0.99)}
		}
	}
	return m
}

type listFlag []string

func (l *listFlag) String() string     { return strings.Join(*l, ",") }
func (l *listFlag) Set(s string) error { *l = append(*l, s); return nil }

func fatal(err error) {
	if err != nil {
		fmt.Fprintln(os.Stderr, "scoreload:", err)
		os.Exit(1)
	}
}

// engineModes says in the output how each -engine waits.
var engineModes = map[string]string{"poll": "loop, never sleeps", "wait": "loop, sleeps until the next event", "net": "goroutine per connection"}

// chooseEngine settles -engine auto. A stream has paced readers, which only
// the goroutine engine has. The database and the origins of W2, W3 and W7
// share the generator's CPUs, so nothing polls there without a pause. The
// scoring plan names the engine itself.
func (cfg *config) chooseEngine() error {
	stream := cfg.workload == "w9" || cfg.workload == "w10"
	switch cfg.engine {
	case "auto":
		cfg.engine = map[string]string{"w1": "poll", "w2": "net", "w3": "net", "w4": "poll", "w7": "wait", "w8": "poll"}[cfg.workload]
		if cfg.engine == "" {
			cfg.engine = "net"
		}
	case "net":
	case "poll", "wait":
		if stream {
			return fmt.Errorf("%s needs -engine net", cfg.workload)
		}
	default:
		return fmt.Errorf("unknown engine %q", cfg.engine)
	}
	return nil
}

func main() {
	cfg := &config{}
	var mode, keyFile, phases, assign string
	var warmup, duration, rate float64
	var level int
	var inject faults
	var depPIDs listFlag
	flag.StringVar(&mode, "mode", "load", "load | control (W1 calibration server) | origins (W3 downstreams) | idle (W5)")
	flag.StringVar(&cfg.addr, "addr", "127.0.0.1:8080", "server address")
	flag.StringVar(&cfg.workload, "workload", "w1", "w1 w2 w3 w4 w7 w8 w9 w10")
	flag.IntVar(&cfg.conns, "conns", 64, "connections")
	flag.Float64Var(&warmup, "warmup", 2, "uncounted seconds before the first phase")
	flag.Float64Var(&duration, "duration", 8, "measured seconds")
	flag.Float64Var(&rate, "rate", 0, "0 = closed loop; >0 = open-loop arrivals/s")
	flag.StringVar(&phases, "phases", "", "open loop rate:seconds,... instead of -rate and -duration")
	flag.DurationVar(&cfg.timeout, "timeout", 100*time.Millisecond, "request deadline from the scheduled arrival")
	flag.StringVar(&cfg.engine, "engine", "auto", "poll (one polling loop per CPU), wait (the same, sleeping when idle), net (a goroutine per connection) or auto")
	flag.StringVar(&assign, "assign", "free", "open loop: which connection takes a slot, free (any that is free) or fixed (slot number modulo connections)")
	flag.DurationVar(&inject.delay, "control-delay", 0, "control mode: extra delay of every -control-delay-every'th answer")
	flag.Int64Var(&inject.every, "control-delay-every", 0, "control mode: 0 = delay none")
	flag.DurationVar(&inject.pause, "control-pause", 0, "control mode: stand still this long every -control-pause-every")
	flag.DurationVar(&inject.pauseEvery, "control-pause-every", time.Second, "control mode")
	flag.DurationVar(&cfg.quantum, "pacer-quantum", 50*time.Microsecond, "minimum spacing of pacer wakeups")
	flag.StringVar(&keyFile, "keys", "", "synthetic W8 key file")
	flag.Int64Var(&cfg.idBase, "id-base", 0, "W7: first key")
	flag.IntVar(&cfg.servicePID, "service-pid", 0, "sample this process tree's CPU across the phases")
	flag.Var(&depPIDs, "dep-pid", "dependency process tree to account separately (repeatable)")
	flag.IntVar(&level, "level", 1000, "idle mode: connections")
	flag.Parse()

	runtime.GOMAXPROCS(runtime.NumCPU()) // the CPU set we are pinned to
	switch mode {
	case "control":
		fatal(control(cfg.addr, inject))
		return
	case "origins":
		fatal(origins())
	}
	for _, p := range depPIDs {
		pid, err := strconv.Atoi(p)
		fatal(err)
		cfg.depPIDs = append(cfg.depPIDs, pid)
	}
	if keyFile != "" {
		fatal(readKeys(keyFile))
	}
	initDigest(cfg.addr)
	cfg.warmup = time.Duration(warmup * 1e9)
	if phases == "" {
		phases = fmt.Sprintf("%g:%g", rate, duration)
	}
	for _, text := range strings.Split(phases, ",") {
		r, d, ok := strings.Cut(text, ":")
		rv, err1 := strconv.ParseFloat(r, 64)
		dv, err2 := strconv.ParseFloat(d, 64)
		if !ok || err1 != nil || err2 != nil || dv <= 0 || rv < 0 {
			fatal(fmt.Errorf("invalid phase %q", text))
		}
		cfg.phases = append(cfg.phases, &phase{rate: rv, duration: time.Duration(dv * 1e9)})
	}
	cfg.open = cfg.phases[0].rate > 0
	if !cfg.open && len(cfg.phases) != 1 {
		fatal(fmt.Errorf("closed loop takes one phase"))
	}
	if mode == "idle" {
		idle(cfg, level)
		return
	}
	if assign != "free" && assign != "fixed" {
		fatal(fmt.Errorf("unknown assignment %q", assign))
	}
	cfg.free = assign == "free"
	cfg.lanes = min(runtime.NumCPU(), cfg.conns)
	fatal(cfg.chooseEngine())

	clients := make([]*client, cfg.conns)
	for i := range clients {
		clients[i] = newClient(cfg)
		// Connect up front so the window does not pay for it.
		if cfg.workload != "w9" {
			fatal(clients[i].connect(0))
		}
		if cfg.engine == "net" || i < cfg.lanes { // client i is the first of lane i
			clients[i].st = cfg.counters()
		}
	}
	var memBefore, memAfter runtime.MemStats
	runtime.ReadMemStats(&memBefore)
	cpus := parseCPUList(allowedCPUs())
	// Twice what reading the CPU counters takes, by a rehearsal, and a bit. The
	// rehearsal meets an idle service: under load the same read took 16 ms
	// where the rehearsal took 2, so the lead is at least 40 ms.
	rehearsal := takeSnapshot(cfg, cpus)
	cfg.lead = max(2*(rehearsal.ended-rehearsal.began)+3e6, int64(40*time.Millisecond))
	cfg.start = mono() + int64(20*time.Millisecond) + cfg.lead
	cfg.wStart = cfg.start + int64(cfg.warmup)
	at := cfg.wStart
	for _, p := range cfg.phases {
		p.start, p.end = at, at+int64(p.duration)
		at = p.end
	}
	cfg.wEnd = at

	var before, after snapshot
	lost := []*stats{}
	for range cfg.phases {
		lost = append(lost, newStats())
	}
	var lanes []*lane
	if cfg.engine != "net" {
		var err error
		lanes, err = runLanes(cfg, clients, cpus, func() { before = takeSnapshot(cfg, cpus) })
		fatal(err)
	} else {
		var sampler sync.WaitGroup
		sampler.Add(1)
		go func() {
			defer sampler.Done()
			time.Sleep(time.Duration(cfg.wStart - cfg.lead - mono()))
			before = takeSnapshot(cfg, cpus)
		}()
		runClients(cfg, clients, lost)
		sampler.Wait()
	}
	// Every answer is in, which can be a little before the end of the window.
	time.Sleep(time.Duration(cfg.wEnd - mono()))
	after = takeSnapshot(cfg, cpus)
	runtime.ReadMemStats(&memAfter)
	var pss int64
	if cfg.servicePID > 0 {
		pss = treePSS(cfg.servicePID)
	}

	var results []map[string]any
	var measured, completed, ok int64
	var confirmed, uncertain int64
	seconds := 0.0
	for p, ph := range cfg.phases {
		total := lost[p]
		merged := map[*stats]bool{} // the clients of a lane share theirs
		for _, c := range clients {
			if !merged[c.st[p]] {
				merged[c.st[p]] = true
				total.merge(c.st[p])
			}
		}
		if cfg.open { // every arrival of the plan ends in exactly one count
			if planned := newSchedule(cfg).parts[p+1].count; total.sent != planned || total.lat.n != planned {
				fatal(fmt.Errorf("phase %d: %d slots planned, %d counted, %d latencies", p, planned, total.sent, total.lat.n))
			}
		}
		results = append(results, summary(total, ph.duration.Seconds(), ph.rate))
		measured += total.sent
		completed += total.completed
		ok += total.ok
		seconds += ph.duration.Seconds()
	}
	for _, c := range clients {
		confirmed += c.tot.confirmed
		uncertain += c.tot.uncertain
	}
	out := []kv{{"workload", cfg.workload}, {"conns", cfg.conns}, {"engine", cfg.engine}, {"engine_mode", engineModes[cfg.engine]}, {"assign", assign}, {"gen_threads", cfg.lanes}, {"warmup_s", warmup}, {"seconds", seconds}}
	for _, k := range []string{"offered", "sent", "ok", "ok_per_second", "rejected", "errors", "timeouts", "expired",
		"overflow", "incorrect", "late", "statuses", "p50_ms", "p99_ms", "p999_ms", "max_ms", "failure_fraction",
		"dispatch_p50_ms", "dispatch_p99_ms", "dispatch_max_ms", "conn_wait_p99_ms", "conn_wait_max_ms", "fast", "paced"} {
		if v, present := results[0][k]; present {
			out = append(out, kv{k, v})
		}
	}
	if len(results) > 1 {
		out = append(out, kv{"phases", results})
	}
	// The counters were read a little before and after the window.
	inWindow := seconds / (float64(after.began-before.began) / 1e9)
	perRequest := func(ticks int64) any {
		// Per correct answer: rejections must not make a request look cheap.
		if ok == 0 {
			return nil
		}
		return round3(float64(ticks) * inWindow * 1000 / clkTck() / float64(ok))
	}
	if lanes != nil {
		var read, turns hist
		var busy int64
		for _, l := range lanes {
			read.merge(&l.read)
			turns.merge(&l.turns)
			busy += l.busy
		}
		// How late an answer can have been read, and how much of the loops'
		// time was work: the polling itself always fills the CPUs.
		out = append(out, kv{"read_delay_p99_ms", read.pct(0.99)}, kv{"read_delay_max_ms", round3(float64(read.max) / 1e6)})
		if cfg.engine == "poll" {
			out = append(out, kv{"gen_loop_max_ms", round3(float64(turns.max) / 1e6)},
				kv{"gen_work_fraction", round3(float64(busy) / 1e9 / seconds / float64(len(lanes)))})
		}
	}
	out = append(out, kv{"steal_ms", after.steal - before.steal}, kv{"snapshots_ms", [2][2]float64{ // from the start of the window
		{round3(float64(before.began-cfg.wStart) / 1e6), round3(float64(before.ended-cfg.wStart) / 1e6)},
		{round3(float64(after.began-cfg.wStart) / 1e6), round3(float64(after.ended-cfg.wStart) / 1e6)}}},
		kv{"snapshot_in_window", before.ended > cfg.wStart || after.began < cfg.wEnd},
		kv{"gen_gc_runs", memAfter.NumGC - memBefore.NumGC}, kv{"gen_gc_pause_ms", round3(float64(memAfter.PauseTotalNs-memBefore.PauseTotalNs) / 1e6)})
	own := (after.gen - before.gen).Seconds() * inWindow
	out = append(out, kv{"gen_cpu_cores", round3(own / seconds)},
		kv{"gen_cpus_busy", round3(float64(after.busy-before.busy) / float64(max(1, after.total-before.total)))})
	if cfg.servicePID > 0 {
		out = append(out, kv{"service_cpu_ms_per_request", perRequest(after.service - before.service)},
			kv{"service_cpu_cores", round3(float64(after.service-before.service) * inWindow / clkTck() / seconds)},
			kv{"service_pss_kib", pss})
	}
	if len(cfg.depPIDs) > 0 {
		out = append(out, kv{"dep_cpu_ms_per_request", perRequest(after.dep - before.dep)},
			kv{"dep_cpu_cores", round3(float64(after.dep-before.dep) * inWindow / clkTck() / seconds)})
	}
	if cfg.workload == "w1" {
		out = append(out, kv{"repeated_ids", repeated(clients)})
	}
	if cfg.workload == "w7" {
		out = append(out, kv{"confirmed_all", confirmed}, kv{"uncertain_all", uncertain})
	}
	emit(out)
}
