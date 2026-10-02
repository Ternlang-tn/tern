// split throughput: the same work as bench/std/tern/strings.tn
package main

import (
	"fmt"
	"strings"
	"time"
)

func randomText(words bool) string {
	alpha := strings.Repeat("abcdefghijklmnopqrstuvwxyz", 6)
	var x uint64 = 12345
	parts := []string{}
	total := 0
	for total < 40000000 {
		x = x*6364136223846793005 + 1442695040888963407
		k := int((int64(x)>>33)&0x7fffffff) % 141
		if words {
			k = 1 + int((int64(x)>>33)&0x7fffffff)%12
		}
		parts = append(parts, alpha[:k])
		total += k + 1
	}
	if words {
		return strings.Join(parts, " ")
	}
	return strings.Join(parts, "\n")
}

func mbps(n, bytes int, d time.Duration) int { return int(float64(n*bytes) / d.Seconds() / 1e6) }

func main() {
	uniform := strings.Repeat("The Quick brown fox, jumps over the lazy dog; 12345 ÉTÉ naïve café.\n", 500000)
	texts := []struct{ name, s, sep string }{{"uniform", uniform, "\n"}, {"lines", randomText(false), "\n"}, {"words", randomText(true), " "}}
	runs := 20
	for _, c := range texts {
		n := 0
		t := time.Now()
		for r := 0; r < runs; r++ {
			parts := strings.Split(c.s, c.sep)
			n += len(parts)
		}
		fmt.Printf("%s_array_MBps %d %d\n", c.name, mbps(runs, len(c.s), time.Since(t)), n)
		n = 0
		t = time.Now()
		for r := 0; r < runs; r++ {
			for w := range strings.SplitSeq(c.s, c.sep) {
				n += len(w)
			}
		}
		fmt.Printf("%s_loop_MBps %d %d\n", c.name, mbps(runs, len(c.s), time.Since(t)), n)
	}
}
