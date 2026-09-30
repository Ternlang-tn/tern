// regex throughput: the same work as bench/std/tern/regex.tn
package main

import (
	"fmt"
	"regexp"
	"strconv"
	"strings"
	"time"
)

func text() string {
	words := []string{"the", "quick", "brown", "fox", "error:", "Warning", "request", "id=42", "data", "2026-09-28", "user", "ada@acme.com", "bob.smith+tag@mail.example.org", "FATAL", "12345", "timeout", "retrying", "Sherlock", "latency", "ok"}
	x := int64(42)
	var b strings.Builder
	for i := 0; i < 1000000; i++ {
		x = (x*1103515245 + 12345) % 2147483648
		b.WriteString(words[(x/65536)%int64(len(words))])
		if i%12 == 11 {
			b.WriteByte('\n')
		} else {
			b.WriteByte(' ')
		}
	}
	return b.String()
}

func mbps(n, bytes int, dt time.Duration) int { return int(float64(n*bytes) / dt.Seconds() / 1e6) }

func main() {
	t := text()
	runs := 5
	cases := [][2]string{{"literal", "Sherlock"}, {"email", `[\w.+-]+@[\w-]+\.[\w.]+`}, {"words_ci", `(?i)error|warning|fatal`}, {"digits", `\b\d+\b`}}
	for _, c := range cases {
		r := regexp.MustCompile(c[1])
		n := 0
		s := time.Now()
		for i := 0; i < runs; i++ {
			n = len(r.FindAllStringIndex(t, -1))
		}
		fmt.Printf("%s_MBps %d %d\n", c[0], mbps(runs, len(t), time.Since(s)), n)
	}
	dates := regexp.MustCompile(`(\d{4})-(\d{2})-(\d{2})`)
	sum := 0
	s := time.Now()
	for i := 0; i < runs; i++ {
		sum = 0
		for _, m := range dates.FindAllStringSubmatch(t, -1) {
			v, _ := strconv.Atoi(m[2])
			sum += v
		}
	}
	fmt.Printf("captures_MBps %d %d\n", mbps(runs, len(t), time.Since(s)), sum)
	ws := regexp.MustCompile(`\s+`)
	out := ""
	s = time.Now()
	for i := 0; i < runs; i++ {
		out = ws.ReplaceAllString(t, "_")
	}
	fmt.Printf("replace_MBps %d %d\n", mbps(runs, len(t), time.Since(s)), len(out))
}
