package main

import (
	"strconv"
	"sync"
	"time"
)

// idle is the W5 epoch: open n keep-alive connections, one W1 probe on each,
// sample the service's memory while all are quiet, then probe each again.
// Source addresses are spread over 127.0.0.2.. to stay within the port range.
func idle(cfg *config, n int) {
	before := treePSS(cfg.servicePID)
	clients := make([]*client, n)
	var failed int64
	var mu sync.Mutex
	probe := func(i int, first bool) {
		c := clients[i]
		if first {
			d := dialer("127.0.0."+strconv.Itoa(2+i/20000), 0)
			conn, err := d.Dial("tcp", cfg.addr)
			if err == nil {
				c.attach(conn)
			}
		}
		ok := false
		if c.conn != nil {
			var k kind
			c.build("w1", int64(i), &k)
			if resp, res := c.roundTrip(&k, time.Now().Add(time.Second)); res == resOK {
				ok, _ = c.verify(&k, &resp)
			}
		}
		if !ok {
			mu.Lock()
			failed++
			mu.Unlock()
		}
	}
	sweep := func(first bool) float64 {
		start := time.Now()
		var wg sync.WaitGroup
		for w := 0; w < 128; w++ {
			wg.Add(1)
			go func() {
				defer wg.Done()
				for i := w; i < n; i += 128 {
					if first {
						clients[i] = newClient(cfg)
					} else if clients[i].conn == nil {
						mu.Lock()
						failed++
						mu.Unlock()
						continue
					}
					probe(i, first)
				}
			}()
		}
		wg.Wait()
		return time.Since(start).Seconds()
	}
	opened := sweep(true)
	time.Sleep(time.Second)
	held := treePSS(cfg.servicePID)
	again := sweep(false)
	emit([]kv{{"mode", "idle"}, {"level", n}, {"failures", failed}, {"open_s", round3(opened)},
		{"reprobe_s", round3(again)}, {"pss_before_kib", before}, {"pss_idle_kib", held}})
}
