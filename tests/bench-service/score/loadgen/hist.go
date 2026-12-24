package main

import (
	"math"
	"math/bits"
)

// ---------------------------------------------------------------- histogram

// hist is a log-linear histogram of nanosecond values with 128 sub-buckets per
// power of two (relative error < 0.4%).
type hist struct {
	counts [64 * 128]int64
	n      int64
	max    int64
}

func bucket(v int64) int {
	if v < 0 {
		v = 0
	}
	if v < 256 {
		return int(v)
	}
	shift := bits.Len64(uint64(v)) - 8
	return 256 + (shift-1)*128 + int(uint64(v)>>uint(shift)) - 128
}

func bucketValue(i int) int64 {
	if i < 256 {
		return int64(i)
	}
	shift := (i-256)/128 + 1
	m := int64((i-256)%128 + 128)
	return m<<uint(shift) + (int64(1)<<uint(shift))/2
}

func (h *hist) add(v int64) {
	h.counts[bucket(v)]++
	h.n++
	if v > h.max {
		h.max = v
	}
}

// touch has the kernel provide the memory now and not during the window.
func (h *hist) touch() {
	for i := 0; i < len(h.counts); i += 256 {
		h.counts[i] = 0
	}
}

func (h *hist) merge(o *hist) {
	for i, c := range o.counts {
		h.counts[i] += c
	}
	h.n += o.n
	if o.max > h.max {
		h.max = o.max
	}
}

// pct returns the value at rank ceil(p*n) in milliseconds, or nil when empty.
func (h *hist) pct(p float64) any {
	if h.n == 0 {
		return nil
	}
	rank := int64(math.Ceil(p * float64(h.n)))
	if rank < 1 {
		rank = 1
	}
	var seen int64
	for i, c := range h.counts {
		seen += c
		if seen >= rank {
			v := bucketValue(i)
			if v > h.max {
				v = h.max
			}
			return round3(float64(v) / 1e6)
		}
	}
	return round3(float64(h.max) / 1e6)
}

func round3(x float64) float64 { return math.Round(x*1000) / 1000 }
