package main

import (
	"bytes"
	"os"
	"sort"
	"strconv"
	"strings"
	"syscall"
	"time"
	"unsafe"
)

func clkTck() float64 { return 100 } // USER_HZ on Linux

// procTimes returns utime+stime+cutime+cstime ticks of pid.
func procTimes(pid int) (self, reaped int64, ok bool) {
	data, err := slurp("/proc/"+strconv.Itoa(pid)+"/stat", make([]byte, 1024))
	if err != nil {
		return 0, 0, false
	}
	i := bytes.LastIndexByte(data, ')')
	if i < 0 {
		return 0, 0, false
	}
	f := strings.Fields(string(data[i+1:]))
	if len(f) < 15 {
		return 0, 0, false
	}
	v := func(k int) int64 { x, _ := strconv.ParseInt(f[k], 10, 64); return x }
	return v(11) + v(12), v(13) + v(14), true
}

// slurp reads a file of /proc. Its system calls keep the goroutine on its
// thread: os.ReadFile lets others run at each of them, and with hundreds of
// busy connections and a file per thread of the service, one sample of the CPU
// counters then took a second.
func slurp(path string, buf []byte) ([]byte, error) {
	name, err := syscall.BytePtrFromString(path)
	if err != nil {
		return nil, err
	}
	at := -100 // AT_FDCWD
	fd, _, errno := syscall.RawSyscall6(syscall.SYS_OPENAT, uintptr(at), uintptr(unsafe.Pointer(name)), syscall.O_RDONLY|syscall.O_CLOEXEC, 0, 0, 0)
	if errno != 0 {
		return nil, errno
	}
	defer syscall.RawSyscall(syscall.SYS_CLOSE, fd, 0, 0)
	for n := 0; ; {
		if n == len(buf) {
			buf = append(buf, make([]byte, len(buf)+512)...)
		}
		got, _, errno := syscall.RawSyscall(syscall.SYS_READ, fd, uintptr(unsafe.Pointer(&buf[n])), uintptr(len(buf)-n))
		if errno == syscall.EINTR {
			continue
		}
		if errno != 0 {
			return nil, errno
		}
		if got == 0 {
			return buf[:n], nil
		}
		n += int(got)
	}
}

func children(pid int) []int {
	var out []int
	root := "/proc/" + strconv.Itoa(pid) + "/task"
	dir, err := os.Open(root)
	if err != nil {
		return nil
	}
	tasks, _ := dir.Readdirnames(-1)
	dir.Close()
	sort.Strings(tasks)
	buf := make([]byte, 4096)
	for _, t := range tasks {
		data, err := slurp(root+"/"+t+"/children", buf)
		if err != nil {
			continue
		}
		for _, s := range strings.Fields(string(data)) {
			if p, err := strconv.Atoi(s); err == nil {
				out = append(out, p)
			}
		}
	}
	return out
}

type treeSample struct {
	root      int64 // root utime+stime+cutime+cstime (bench-server.py's measure)
	total     int64 // root plus every live descendant's own and reaped time
	processes int
}

func sampleTree(pid int) treeSample {
	var s treeSample
	seen := map[int]bool{}
	var walk func(p int, isRoot bool)
	walk = func(p int, isRoot bool) {
		if seen[p] {
			return
		}
		seen[p] = true
		kids := children(p)
		self, reaped, ok := procTimes(p)
		if !ok {
			return
		}
		s.processes++
		s.total += self + reaped
		if isRoot {
			s.root = self + reaped
		}
		for _, k := range kids {
			walk(k, false)
		}
	}
	walk(pid, true)
	return s
}

func rusageSelf() time.Duration {
	var ru syscall.Rusage
	syscall.Getrusage(syscall.RUSAGE_SELF, &ru)
	return time.Duration(ru.Utime.Nano() + ru.Stime.Nano())
}

func parseCPUList(s string) []int {
	var out []int
	for _, part := range strings.Split(strings.TrimSpace(s), ",") {
		if part == "" {
			continue
		}
		if a, b, ok := strings.Cut(part, "-"); ok {
			x, _ := strconv.Atoi(a)
			y, _ := strconv.Atoi(b)
			for i := x; i <= y; i++ {
				out = append(out, i)
			}
		} else if x, err := strconv.Atoi(part); err == nil {
			out = append(out, x)
		}
	}
	return out
}

func allowedCPUs() string {
	data, err := os.ReadFile("/proc/self/status")
	if err != nil {
		return ""
	}
	for _, line := range strings.Split(string(data), "\n") {
		if strings.HasPrefix(line, "Cpus_allowed_list:") {
			return strings.TrimSpace(strings.TrimPrefix(line, "Cpus_allowed_list:"))
		}
	}
	return ""
}

// cpuTicks returns busy and total ticks summed over cpus from /proc/stat.
func cpuTicks(cpus []int) (busy, total int64) {
	data, err := os.ReadFile("/proc/stat")
	if err != nil {
		return 0, 0
	}
	want := map[string]bool{}
	for _, c := range cpus {
		want["cpu"+strconv.Itoa(c)] = true
	}
	for _, line := range strings.Split(string(data), "\n") {
		f := strings.Fields(line)
		if len(f) < 8 || !want[f[0]] {
			continue
		}
		var sum, idle int64
		for i := 1; i < len(f) && i <= 8; i++ { // user..steal; guest is inside user
			x, _ := strconv.ParseInt(f[i], 10, 64)
			sum += x
			if i == 4 || i == 5 { // idle, iowait
				idle += x
			}
		}
		busy += sum - idle
		total += sum
	}
	return busy, total
}

// stealMillis is the time the hypervisor kept from all CPUs of the machine.
func stealMillis() int64 {
	data, _ := os.ReadFile("/proc/stat")
	line, _, _ := strings.Cut(string(data), "\n")
	f := strings.Fields(line)
	if len(f) < 9 {
		return 0
	}
	ticks, _ := strconv.ParseInt(f[8], 10, 64)
	return ticks * 1000 / int64(clkTck())
}

// treePSS sums the proportional set size of a process tree in KiB.
func treePSS(pid int) (kib int64) {
	seen := map[int]bool{}
	var walk func(int)
	walk = func(p int) {
		if seen[p] {
			return
		}
		seen[p] = true
		data, err := os.ReadFile("/proc/" + strconv.Itoa(p) + "/smaps_rollup")
		if err == nil {
			for _, line := range strings.Split(string(data), "\n") {
				if f := strings.Fields(line); len(f) >= 2 && f[0] == "Pss:" {
					v, _ := strconv.ParseInt(f[1], 10, 64)
					kib += v
				}
			}
		}
		for _, k := range children(p) {
			walk(k)
		}
	}
	walk(pid)
	return kib
}
