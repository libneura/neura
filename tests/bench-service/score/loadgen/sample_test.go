package main

import (
	"os"
	"os/exec"
	"runtime"
	"slices"
	"strings"
	"sync/atomic"
	"testing"
	"time"
)

func TestSlurpReadsWhatReadFileDoes(t *testing.T) {
	path := t.TempDir() + "/file"
	for _, size := range []int{0, 1, 511, 512, 513, 4096, 100_000} {
		want := strings.Repeat("x", size)
		if err := os.WriteFile(path, []byte(want), 0o600); err != nil {
			t.Fatal(err)
		}
		for _, room := range []int{0, 1, 512} {
			if got, err := slurp(path, make([]byte, room)); err != nil || string(got) != want {
				t.Fatalf("%d bytes, room for %d: %d bytes, %v", size, room, len(got), err)
			}
		}
	}
	if _, err := slurp(path+"-missing", nil); err == nil {
		t.Fatal("a missing file was read")
	}
	if _, err := slurp("a\x00b", nil); err == nil {
		t.Fatal("a name with a zero byte was read")
	}
}

// A sample beside many busy goroutines, of a process with children that
// different threads started.
func TestSampleTreeBesideBusyGoroutines(t *testing.T) {
	var pids []int
	for range 3 {
		sleep := exec.Command("sleep", "60")
		if err := sleep.Start(); err != nil {
			t.Fatal(err)
		}
		defer func() { sleep.Process.Kill(); sleep.Wait() }()
		pids = append(pids, sleep.Process.Pid)
	}
	var stop atomic.Bool
	defer stop.Store(true)
	for range 200 * runtime.GOMAXPROCS(0) {
		go func() {
			for !stop.Load() {
				time.Sleep(10 * time.Microsecond)
			}
		}()
	}
	found := children(os.Getpid())
	for _, pid := range pids {
		if !slices.Contains(found, pid) {
			t.Fatalf("child %d is not among %v", pid, found)
		}
	}
	for busy := rusageSelf() + 50*time.Millisecond; rusageSelf() < busy; {
		// The kernel counts in ticks of 10 ms.
	}
	if s := sampleTree(os.Getpid()); s.processes < 4 || s.total <= 0 {
		t.Fatalf("%+v", s)
	}
}
