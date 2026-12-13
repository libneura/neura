// Fixed-work counterparts of ../neura. All inputs are the fixtures' positive sizes.
package main

import (
	"fmt"
	"os"
	"strconv"
	"strings"
	"time"
)

const mask = 1<<30 - 1

func collatz(n int) string {
	best, longest, total := 0, int64(0), int64(0)
	for start := 1; start <= n; start++ {
		length := int64(1)
		for value := int64(start); value != 1; length++ {
			if value%2 == 0 {
				value /= 2
			} else {
				value = 3*value + 1
			}
		}
		total += length
		if length > longest {
			best, longest = start, length
		}
	}
	return fmt.Sprintln("collatz", best, longest, total)
}

func mandelbrot(n int) string {
	inside, sum := 0, int64(0)
	for y := 0; y < n; y++ {
		ci := 2*float64(y)/float64(n) - 1
		for x := 0; x < n; x++ {
			cr := 2*float64(x)/float64(n) - 1.5
			zr, zi, tr, ti := 0.0, 0.0, 0.0, 0.0
			for i := 0; i < 50 && tr+ti <= 4; i++ {
				zi = float64(2*zr*zi) + ci // round the multiply before the addition
				zr = tr - ti + cr
				tr, ti = zr*zr, zi*zi
			}
			bit := int64(0)
			if tr+ti <= 4 {
				inside++
				bit = 1
			}
			sum = (sum*31 + bit) & mask
		}
	}
	return fmt.Sprintln("mandelbrot", inside, sum)
}

type node struct{ left, right *node }

func tree(depth int) *node {
	root := new(node)
	if depth > 0 {
		root.left, root.right = tree(depth-1), tree(depth-1)
	}
	return root
}

func count(root *node) int {
	if root.left == nil {
		return 1
	}
	return 1 + count(root.left) + count(root.right)
}

func binaryTrees(n int) string {
	n = max(n, 6)
	var s strings.Builder
	fmt.Fprintf(&s, "stretch tree of depth %d check: %d\n", n+1, count(tree(n+1)))
	live := tree(n)
	for depth := 4; depth <= n; depth += 2 {
		iterations := 1 << (n - depth + 4)
		total := 0
		for i := 0; i < iterations; i++ {
			total += count(tree(depth))
		}
		fmt.Fprintf(&s, "%d trees of depth %d check: %d\n", iterations, depth, total)
	}
	fmt.Fprintf(&s, "long lived tree of depth %d check: %d\n", n, count(live))
	return s.String()
}

type generator int64

func (g *generator) next() int64 {
	*g = (*g*1103515245 + 12345) & 2147483647
	return int64(*g)
}

type particle struct {
	value        int64
	born, visits int32
}

func objectChurn(n int) string {
	rnd := generator(12345)
	var survivors []*particle
	var sum int64
	for round := int32(0); round < int32(n); round++ {
		generation := make([]*particle, len(survivors), len(survivors)+256)
		copy(generation, survivors)
		first := len(generation)
		for i := 0; i < 256; i++ {
			generation = append(generation, &particle{value: rnd.next() % 100000, born: round})
		}
		for i := first; i < len(generation); i += 3 {
			generation[i] = &particle{value: rnd.next() % 100000, born: round}
		}
		next := make([]*particle, 0, len(generation))
		var total int64
		for _, p := range generation {
			p.visits++
			if p.value%16 == 0 && round-p.born < 64 {
				next = append(next, p)
				total = (total + p.value + int64(p.visits)) & mask
			}
		}
		survivors = next
		sum = (sum*31 + int64(len(survivors)) + total) & mask
	}
	return fmt.Sprintln("object-churn", len(survivors), sum)
}

// Built-in maps have no iteration order. Keep the insertion sequence and
// consult the table for the current value and deletion state at traversal.
func hashMap(n int) string {
	order := make([]int64, 0, n)
	entries := make(map[int64]int64, n)
	for i := int64(0); i < int64(n); i++ {
		key := i * 7919
		entries[key] = i
		order = append(order, key)
	}
	var total, sum int64
	for i := int64(0); i < int64(n); i++ {
		value, ok := entries[i*7919]
		if !ok {
			value = -1
		}
		total += value
	}
	for i := int64(0); i < int64(n); i += 2 {
		entries[i*7919] = 0
	}
	for i := int64(0); i < int64(n); i += 4 {
		delete(entries, i*7919)
	}
	for _, key := range order {
		if value, ok := entries[key]; ok {
			sum = (sum*31 + key*3 + value) & mask
		}
	}
	return fmt.Sprintln("hash-map", len(entries), total, sum)
}

func fold(sum int64, text string) int64 {
	for i := 0; i < len(text); i++ {
		sum = (sum*31 + int64(text[i])) & mask
	}
	return sum
}

func stringBuilding(n int) string {
	buf := make([]byte, 0, n*12)
	for i := 0; i < n; i++ {
		buf = append(buf, "item "...)
		buf = strconv.AppendInt(buf, int64(i), 10)
		buf = append(buf, ';')
	}
	text := string(buf)
	return fmt.Sprintln("string-building", len(text), fold(0, text))
}

func textSplit(n int) string {
	words := [...]string{"alpha", "beta", "gamma", "delta"}
	rnd := generator(12345)
	var matches, bytes int
	var sum int64
	for i := 0; i < n; i++ {
		var buf [80]byte
		line := buf[:0]
		for j := 0; j < 8; j++ {
			seed := rnd.next()
			if j > 0 {
				line = append(line, ',')
			}
			line = append(line, "  "[:seed%3]...)
			if seed%4 == 0 {
				line = append(line, words[(seed>>8)%4]...)
			} else {
				line = strconv.AppendInt(line, (seed>>8)%200000-100000, 10)
			}
			if (seed>>4)%2 == 0 {
				line = append(line, "  "...)
			}
		}
		parts := strings.Split(string(line), ",")
		for k, part := range parts {
			parts[k] = strings.TrimSpace(part)
			if parts[k] == "beta" {
				matches++
			}
		}
		joined := strings.Join(parts, "|")
		bytes += len(joined)
		sum = fold(sum, joined)
	}
	return fmt.Sprintln("text-split", matches, bytes, sum)
}

func parseInt(line string, at int) (value int32, offset int, failure string) {
	negative := at < len(line) && line[at] == '-'
	if negative {
		at++
	}
	if at == len(line) {
		return 0, at, "empty number"
	}
	if len(line)-at > 9 {
		return 0, at, "too many digits"
	}
	for ; at < len(line); at++ {
		digit := line[at] - '0'
		if digit > 9 {
			return 0, at, "invalid digit"
		}
		value = value*10 + int32(digit)
	}
	if negative {
		value = -value
	}
	return value, 0, ""
}

func parseResults(n int) string {
	keys := [...]string{"id", "size", "count", "weight"}
	lines := make([]string, 1000)
	rnd := generator(12345)
	for i := range lines {
		seed := rnd.next()
		key := keys[seed%4]
		num := strconv.FormatInt((seed>>4)%1000000, 10)
		switch (seed >> 24) % 10 {
		case 0:
			lines[i] = key + num
		case 1:
			lines[i] = key + "=" + num + "x"
		case 2:
			lines[i] = key + "="
		case 3:
			lines[i] = "colour=" + num
		case 4:
			lines[i] = key + "=" + num + "0000000000"
		case 5:
			lines[i] = key + "=-" + num
		default:
			lines[i] = key + "=" + num
		}
	}
	var parsed, missing, invalid, unknown int
	var sum int64
	for round := 0; round < n; round++ {
		for _, line := range lines {
			at := strings.IndexByte(line, '=')
			if at <= 0 {
				missing++
				continue
			}
			value, offset, failure := parseInt(line, at+1)
			if failure != "" {
				invalid++
				sum = (sum*31 + int64(offset)) & mask
				continue
			}
			var weight int64
			switch line[:at] {
			case "id":
				weight = 1
			case "size":
				weight = 3
			case "count":
				weight = 5
			case "weight":
				weight = 7
			default:
				unknown++
				continue
			}
			parsed++
			sum = (sum*31 + int64(value)*weight + int64(round)) & mask
		}
	}
	return fmt.Sprintln("parse-results", parsed, missing, invalid, unknown, sum)
}

func main() {
	run := map[string]func(int) string{
		"collatz": collatz, "mandelbrot": mandelbrot, "binary-trees": binaryTrees,
		"object-churn": objectChurn, "hash-map": hashMap, "string-building": stringBuilding,
		"text-split": textSplit, "parse-results": parseResults,
	}[os.Args[1]]
	n, err := strconv.Atoi(os.Args[2])
	if err != nil || n < 1 || run == nil {
		panic("invalid workload or size")
	}
	if len(os.Args) == 3 {
		fmt.Print(run(n))
		return
	}
	warmups, wErr := strconv.Atoi(os.Args[3])
	samples, sErr := strconv.Atoi(os.Args[4])
	if wErr != nil || sErr != nil || warmups < 1 || samples < 1 {
		panic("invalid warmup or sample count")
	}
	var expected string
	for i := 0; i < warmups+samples; i++ {
		start := time.Now()
		output := run(n)
		elapsed := time.Since(start)
		if i == 0 {
			expected = output
		} else if expected != output {
			panic("different output")
		}
		if i >= warmups {
			fmt.Fprintln(os.Stderr, "sample", elapsed.Seconds())
		}
	}
	fmt.Print(expected)
}
