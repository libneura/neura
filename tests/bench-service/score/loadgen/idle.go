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
	probe := func(i int, first bool) string {
		c := clients[i]
		if first {
			d := dialer("127.0.0."+strconv.Itoa(2+i/20000), 0)
			conn, err := d.Dial("tcp", cfg.addr)
			if err != nil {
				return "connect"
			}
			c.attach(conn)
		} else if c.conn == nil {
			return "not open"
		}
		var k kind
		c.build("w1", int64(i), &k)
		resp, res := c.roundTrip(&k, time.Now().Add(time.Second))
		switch res {
		case resOK:
			if good, _ := c.verify(&k, &resp); good {
				return ""
			}
			if resp.status != k.status {
				return "status " + strconv.Itoa(resp.status)
			}
			return "wrong answer"
		case resTimeout:
			return "timeout"
		}
		return "connection"
	}
	sweep := func(first bool) (float64, map[string]int) {
		start := time.Now()
		failed := map[string]int{}
		var wg sync.WaitGroup
		var mu sync.Mutex
		for w := 0; w < 128; w++ {
			wg.Add(1)
			go func() {
				defer wg.Done()
				for i := w; i < n; i += 128 {
					if first {
						clients[i] = newClient(cfg)
					}
					if why := probe(i, first); why != "" {
						mu.Lock()
						failed[why]++
						mu.Unlock()
					}
				}
			}()
		}
		wg.Wait()
		return time.Since(start).Seconds(), failed
	}
	opened, openFailed := sweep(true)
	time.Sleep(time.Second)
	held := treePSS(cfg.servicePID)
	again, againFailed := sweep(false)
	failures := 0
	for _, kinds := range []map[string]int{openFailed, againFailed} {
		for _, count := range kinds {
			failures += count
		}
	}
	emit([]kv{{"mode", "idle"}, {"level", n}, {"failures", failures}, {"open_failures", openFailed},
		{"reprobe_failures", againFailed}, {"open_s", round3(opened)}, {"reprobe_s", round3(again)},
		{"pss_before_kib", before}, {"pss_idle_kib", held}})
}
