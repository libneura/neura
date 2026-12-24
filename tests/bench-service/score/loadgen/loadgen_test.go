package main

import (
	"bufio"
	"bytes"
	"encoding/json"
	"fmt"
	"math"
	"net"
	"os"
	"os/exec"
	"runtime"
	"strconv"
	"strings"
	"sync/atomic"
	"syscall"
	"testing"
	"time"
)

// The tests run this binary as the generator and the control server.
func TestMain(m *testing.M) {
	if os.Getenv("SCORELOAD_MAIN") != "" {
		main()
		return
	}
	os.Exit(m.Run())
}

// Both programs poll, so each gets its own CPUs, as in a measurement.
func command(cpus string, args ...string) *exec.Cmd {
	c := exec.Command(os.Args[0], args...)
	if runtime.NumCPU() >= 4 {
		c = exec.Command("taskset", append([]string{"-c", cpus, os.Args[0]}, args...)...)
	}
	c.Env = append(os.Environ(), "SCORELOAD_MAIN=1")
	c.Stderr = os.Stderr
	return c
}

func generate(t *testing.T, addr, engine string, args ...string) map[string]any {
	t.Helper()
	drive, assign, _ := strings.Cut(engine, "/")
	out, err := command("2-3", append([]string{"-addr", addr, "-engine", drive, "-assign", assign}, args...)...).Output()
	if err != nil {
		t.Fatalf("%s: %v", engine, err)
	}
	var m map[string]any
	if err := json.Unmarshal(out, &m); err != nil {
		t.Fatal(err)
	}
	return m
}

// controlServer starts -mode control; stop returns its own counts.
func controlServer(t *testing.T, args ...string) (addr string, stop func() map[string]any) {
	t.Helper()
	c := command("0-1", append([]string{"-mode", "control", "-addr", "127.0.0.1:0"}, args...)...)
	pipe, err := c.StdoutPipe()
	if err != nil {
		t.Fatal(err)
	}
	if err := c.Start(); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { c.Process.Kill() })
	r := bufio.NewReader(pipe)
	line, _ := r.ReadString('\n')
	r.ReadString('\n')
	return strings.TrimSpace(strings.TrimPrefix(line, "listening on http://")), func() map[string]any {
		c.Process.Signal(syscall.SIGTERM)
		var m map[string]any
		if err := json.NewDecoder(r).Decode(&m); err != nil {
			t.Fatal(err)
		}
		c.Wait()
		return m
	}
}

func num(t *testing.T, m map[string]any, key string) float64 {
	t.Helper()
	v, ok := m[key].(float64)
	if !ok {
		t.Fatalf("no number %q in %v", key, m)
	}
	return v
}

// slack is how far above the calculated value a time may lie. On a machine
// that is building something else only the lower bounds mean anything: run
// with SCORELOAD_QUIET=1 on a quiet one to check both.
func slack() float64 {
	if os.Getenv("SCORELOAD_QUIET") != "" {
		return 1.05
	}
	return 1000
}

// Every engine with both ways to give slots to connections.
var engines = []string{"net/free", "poll/free", "wait/free", "net/fixed", "poll/fixed", "wait/fixed"}

func TestScheduleIsTheFormula(t *testing.T) {
	for _, rates := range [][]float64{{1000}, {3333.3}, {7, 100000.1, 0.8}, {59999.9, 1}} {
		cfg := &config{start: 12345, wStart: 12345 + 333333333}
		at := cfg.wStart
		for _, r := range rates {
			cfg.phases = append(cfg.phases, &phase{rate: r, start: at, end: at + 1e9 + 7})
			at += 1e9 + 7
		}
		s, n := newSchedule(cfg), int64(0)
		all := append([]*phase{{rate: rates[0], start: cfg.start, end: cfg.wStart}}, cfg.phases...)
		for p, ph := range all {
			for i := int64(0); ; i++ {
				due := ph.start + int64(float64(i)*1e9/ph.rate)
				if due >= ph.end {
					break
				}
				if got := s.at(n); got != (slot{n, due, p - 1}) {
					t.Fatalf("rates %v slot %d: %v, want due %d index %d", rates, n, got, due, p-1)
				}
				n++
			}
		}
		if n != s.total {
			t.Fatalf("rates %v: total %d, want %d", rates, s.total, n)
		}
	}
}

func TestHistogramRank(t *testing.T) {
	var h hist
	for i := int64(1); i <= 1000; i++ {
		h.add(i * 1e6)
	}
	for p, want := range map[float64]float64{0.5: 500, 0.99: 990, 0.999: 999, 1: 1000} {
		if got := h.pct(p).(float64); math.Abs(got-want) > want*0.004 {
			t.Errorf("p%v = %v, want %v", p, got, want)
		}
	}
}

// fickle answers W1 requests by their number, so that each outcome can be
// counted in advance. Requests of the warmup are answered correctly.
func fickle(t *testing.T, first int64) (string, *[10]atomic.Int64) {
	ln, err := net.Listen("tcp4", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { ln.Close() })
	var seen [10]atomic.Int64
	serve := func(conn net.Conn) {
		defer conn.Close()
		br := bufio.NewReader(conn)
		for {
			target, err := requestTarget(br)
			if err != nil {
				return
			}
			_, query, _ := bytes.Cut(target, []byte("?"))
			n, _ := strconv.ParseInt(strings.TrimPrefix(string(query), "n="), 10, 64)
			answer := func(status, media, query string) string {
				body := fmt.Sprintf(`{"method":"GET","query":"%s","client":"127.0.0.1","id":"0123456789abcdef-01234567"}`, query)
				return fmt.Sprintf("HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %d\r\n\r\n%s", status, media, len(body), body)
			}
			good := answer("200 OK", "application/json", string(query))
			mode := int64(0)
			if n >= first {
				mode = n % 100
			}
			if mode < 10 {
				seen[mode].Add(1)
			}
			switch mode {
			case 1: // wrong body
				good = answer("200 OK", "application/json", "n=0")
			case 2: // wrong media type
				good = answer("200 OK", "text/plain", string(query))
			case 3:
				good = answer("503 Service Unavailable", "application/json", string(query))
			case 4: // closed without an answer
				return
			case 5: // never answered
				time.Sleep(time.Second)
				return
			case 6: // in three pieces
				conn.Write([]byte(good[:20]))
				time.Sleep(2 * time.Millisecond)
				conn.Write([]byte(good[20:90]))
				time.Sleep(2 * time.Millisecond)
				good = good[90:]
			case 7: // correct, then closed as announced
				conn.Write([]byte(strings.Replace(good, "\r\n", "\r\nConnection: close\r\n", 1)))
				return
			case 8: // not HTTP
				good = "nonsense\r\n\r\n"
			case 9: // correct but after the deadline of the slot: never read in time
				time.Sleep(130 * time.Millisecond)
			}
			if _, err := conn.Write([]byte(good)); err != nil {
				return
			}
		}
	}
	go func() {
		for {
			conn, err := ln.Accept()
			if err != nil {
				return
			}
			go serve(conn)
		}
	}()
	return ln.Addr().String(), &seen
}

func TestEveryOutcomeIsCounted(t *testing.T) {
	for _, engine := range engines {
		t.Run(engine, func(t *testing.T) {
			addr, seen := fickle(t, 500)
			// 500 warmup slots, then 2000; 200 connections, so that a slot does not wait for a slow one.
			m := generate(t, addr, engine, "-conns", "200", "-warmup", "0.5", "-duration", "2", "-rate", "1000", "-timeout", "100ms")
			const each = 20 // of every 100 numbers one of each kind
			want := map[string]float64{"sent": 2000, "ok": 2000 - 7*each, "incorrect": 2 * each, "rejected": each,
				"errors": 2 * each, "timeouts": 2 * each, "expired": 0, "overflow": 0, "late": 0}
			for key, value := range want {
				if got := num(t, m, key); got != value {
					t.Errorf("%s = %v, want %v", key, got, value)
				}
			}
			if s := m["statuses"].(map[string]any); num(t, s, "503") != each || num(t, s, "200") != 2000-5*each {
				t.Errorf("statuses %v", s)
			}
			// That server gives every answer the same id: all correct ones but the first repeat
			// it, those of the warmup included.
			if n := num(t, m, "repeated_ids"); n != 500+2000-7*each-1 {
				t.Errorf("%v repeated ids", n)
			}
			for mode := 1; mode < 10; mode++ {
				if n := seen[mode].Load(); n != each {
					t.Errorf("the server saw %d requests of kind %d, want %d", n, mode, each)
				}
			}
			if p := num(t, m, "max_ms"); p < 100 || p > 200*slack() {
				t.Errorf("the slowest slot took %v ms, want the 100 ms deadline", p)
			}
		})
	}
}

// One connection and a server that needs 10 ms per answer at 200 slots/s: the
// queue grows by 5 ms per slot, and all of it has to be in the latency.
func TestBusyConnectionIsCounted(t *testing.T) {
	for _, engine := range engines {
		t.Run(engine, func(t *testing.T) {
			addr, stop := controlServer(t, "-control-delay-every", "1", "-control-delay", "10ms")
			m := generate(t, addr, engine, "-conns", "1", "-warmup", "0", "-duration", "0.5", "-rate", "200", "-timeout", "60s")
			// Slot i (0..99) is due at 5i ms and answered at 10(i+1) ms: latency 10+5i ms.
			// Every exchange before it adds its own wake-ups, for which 1 ms is allowed.
			for key, slot := range map[string]float64{"p50_ms": 49, "p99_ms": 98, "conn_wait_max_ms": 99} {
				want := 10 + 5*slot
				if key == "conn_wait_max_ms" {
					want = 5 * slot
				}
				if got := num(t, m, key); got < want*0.99 || got > want+(slot+1)*(slack()-0.05) {
					t.Errorf("%s = %v, want %v", key, got, want)
				}
			}
			if num(t, m, "dispatch_p50_ms") > 5*slack() {
				t.Errorf("waiting for the connection was counted as the generator's delay: %v", m)
			}
			if num(t, m, "repeated_ids") != 0 {
				t.Errorf("%v repeated ids of a server that counts them", m["repeated_ids"])
			}
			if served := num(t, stop(), "served"); num(t, m, "ok") != 100 || served != 100 {
				t.Errorf("ok %v, served %v, want 100", m["ok"], served)
			}
		})
	}
}

// Slots that could not be sent before their deadline are failures, not omissions.
func TestExpiredSlotsAreCounted(t *testing.T) {
	for _, engine := range engines {
		t.Run(engine, func(t *testing.T) {
			addr, stop := controlServer(t, "-control-delay-every", "1", "-control-delay", "10ms")
			m := generate(t, addr, engine, "-conns", "1", "-warmup", "0", "-duration", "1", "-rate", "400", "-timeout", "50ms")
			sum := num(t, m, "ok") + num(t, m, "late") + num(t, m, "timeouts") + num(t, m, "errors") + num(t, m, "expired")
			if num(t, m, "sent") != 400 || sum != 400 {
				t.Errorf("sent %v, outcomes %v, want 400: %v", m["sent"], sum, m)
			}
			if num(t, m, "expired") < 180 {
				t.Errorf("only %v slots expired", m["expired"])
			}
			if s := stop(); num(t, s, "served")+num(t, s, "abandoned")+num(t, m, "expired") != 400 {
				t.Errorf("server %v, expired %v, want 400", s, m["expired"])
			}
		})
	}
}

func TestRefusedConnectionsAreCounted(t *testing.T) {
	for _, engine := range engines {
		t.Run(engine, func(t *testing.T) {
			// The service closes its port after the generator's first connections.
			ln, err := net.Listen("tcp4", "127.0.0.1:0")
			if err != nil {
				t.Fatal(err)
			}
			go func() {
				var open []net.Conn
				for len(open) < 4 {
					conn, err := ln.Accept()
					if err != nil {
						return
					}
					open = append(open, conn)
				}
				ln.Close()
				for _, conn := range open {
					conn.Close()
				}
			}()
			m := generate(t, ln.Addr().String(), engine, "-conns", "4", "-warmup", "0", "-duration", "0.5", "-rate", "400")
			if num(t, m, "sent") != 200 || num(t, m, "errors") != 200 {
				t.Errorf("sent %v errors %v, want 200", m["sent"], m["errors"])
			}
		})
	}
}

// Reading the CPU counters holds up whoever does it, so it may not touch the window.
func TestSnapshotsAreOutsideTheWindow(t *testing.T) {
	for _, engine := range engines {
		t.Run(engine, func(t *testing.T) {
			addr, _ := controlServer(t)
			m := generate(t, addr, engine, "-conns", "8", "-warmup", "0.5", "-duration", "0.5", "-rate", "500",
				"-service-pid", strconv.Itoa(os.Getpid()))
			var at [2][2]float64
			raw, _ := json.Marshal(m["snapshots_ms"])
			if err := json.Unmarshal(raw, &at); err != nil {
				t.Fatal(err)
			}
			inside := at[0][1] > 0 || at[1][0] < 500
			if m["snapshot_in_window"] != inside || at[0][0] >= at[0][1] || at[1][0] >= at[1][1] {
				t.Errorf("snapshots at %v, reported in the window: %v", at, m["snapshot_in_window"])
			}
			if at[1][0] < 500 {
				t.Errorf("the closing snapshot at %v begins before the end of the window", at)
			}
			if slack() < 2 && inside { // a lane without its CPU starts late, and says so
				t.Errorf("snapshots at %v touch the window", at)
			}
		})
	}
}

func TestClosedLoopCounts(t *testing.T) {
	for _, engine := range engines {
		t.Run(engine, func(t *testing.T) {
			addr, stop := controlServer(t)
			m := generate(t, addr, engine, "-conns", "8", "-warmup", "0", "-duration", "0.5", "-rate", "0")
			s, sent := stop(), num(t, m, "sent")
			if num(t, m, "ok") == 0 || num(t, m, "ok")+num(t, m, "late")+num(t, m, "timeouts") != sent ||
				num(t, s, "served")+num(t, s, "abandoned") != sent {
				t.Errorf("generator %v, server %v", m, s)
			}
			if _, present := m["dispatch_p99_ms"]; present {
				t.Error("a closed loop has no dispatch time")
			}
		})
	}
}

// Two of 16 connections are held for 80 ms, out of every 100 slots. While others
// are idle no slot waits, unless it belongs to a held connection.
func TestFreeConnectionsTakeTheSlots(t *testing.T) {
	for _, engine := range engines {
		t.Run(engine, func(t *testing.T) {
			addr, stop := controlServer(t, "-control-delay-every", "50", "-control-delay", "80ms")
			m := generate(t, addr, engine, "-conns", "16", "-warmup", "0", "-duration", "2", "-rate", "1000", "-timeout", "10s")
			wait, p50 := num(t, m, "conn_wait_max_ms"), num(t, m, "p50_ms")
			if strings.HasSuffix(engine, "/fixed") {
				if wait < 60 { // the slot 16 ms after a held one waits for the other 64
					t.Errorf("no slot waited for its held connection: %v", m)
				}
			} else if slack() < 2 && wait > 10 {
				t.Errorf("a slot waited %v ms while connections were idle", wait)
			}
			if p50 > 10*slack() || num(t, m, "ok") != 2000 || num(t, stop(), "served") != 2000 {
				t.Errorf("p50 %v ms, %v", p50, m)
			}
			if m["assign"] != strings.SplitN(engine, "/", 2)[1] {
				t.Errorf("assign %v", m["assign"])
			}
		})
	}
}

// The control server streams W9's blocks, to fast and to paced readers.
func TestControlStreams(t *testing.T) {
	addr, stop := controlServer(t)
	m := generate(t, addr, "net/free", "-workload", "w9", "-conns", "32", "-warmup", "0", "-duration", "2", "-rate", "10", "-timeout", "10s")
	if num(t, m, "ok") != 20 || num(t, stop(), "served") != 20 {
		t.Errorf("not every stream was correct: %v", m)
	}
	for _, class := range []string{"fast", "paced"} {
		if part, ok := m[class].(map[string]any); !ok || num(t, part, "ok") != 10 {
			t.Errorf("%s readers: %v", class, m[class])
		}
	}
	// 127 pauses of 20 ms lie between the 128 parts that a paced reader takes.
	if paced := m["paced"].(map[string]any); num(t, paced, "p99_ms") < 2540 {
		t.Errorf("paced readers finished early: %v", paced)
	}
}

// The one-second bins of W6's recovery are phases of their own. With thousands
// of connections they must not each cost a set of histograms (7 GB before).
func TestManyPhasesNeedLittleMemory(t *testing.T) {
	addr, _ := controlServer(t)
	phases := strings.TrimSuffix(strings.Repeat("2000:0.05,", 22), ",")
	command := exec.Command(os.Args[0], "-addr", addr, "-workload", "w1", "-conns", "2000", "-warmup", "0", "-engine", "poll", "-phases", phases)
	command.Env = append(os.Environ(), "SCORELOAD_MAIN=1")
	if out, err := command.CombinedOutput(); err != nil {
		t.Fatalf("%v: %s", err, out)
	}
	if peak := command.ProcessState.SysUsage().(*syscall.Rusage).Maxrss; peak > 600<<10 {
		t.Errorf("%d MiB of memory", peak>>10)
	}
}
