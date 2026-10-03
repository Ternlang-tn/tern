//go:build ignore

// gzip: the same work as bench/std/tern/gzip.tn, with compress/gzip (writers reused with
// Reset, as a server would).
package main

import (
	"bytes"
	"compress/gzip"
	"fmt"
	"io"
	"strings"
	"time"
)

func logs() string {
	levels := []string{"info", "info", "info", "warn", "error", "debug"}
	msgs := []string{"user login", "order created", "payment declined", "cache miss", "request done", "retrying upstream"}
	paths := []string{"/api/v1/users", "/api/v1/orders", "/healthz", "/api/v1/search", "/static/app.js"}
	var x int64 = 7
	var b strings.Builder
	for b.Len() < 40000000 {
		x = x*6364136223846793005 + 1442695040888963407
		v := int64(uint64(x)>>33) & 0x7fffffff
		fmt.Fprintf(&b, "2026-10-02T12:%d:%dZ level=%s msg=\"%s\" user_id=%d ip=10.0.%d.%d latency_ms=%d path=%s\n",
			v%60, (v/60)%60, levels[v%6], msgs[(v/6)%6], v%100000, (v/7)%256, (v/11)%256, v%900, paths[(v/13)%5])
	}
	return b.String()
}

func mbps(n int, dt time.Duration) int { return int(float64(n) / dt.Seconds() / 1e6) }

func main() {
	data := []byte(logs())
	runs := 3
	var g []byte
	for _, level := range []int{1, 6} {
		best := time.Hour
		for r := 0; r < runs; r++ {
			t := time.Now()
			var buf bytes.Buffer
			w, _ := gzip.NewWriterLevel(&buf, level)
			w.Write(data)
			w.Close()
			g = buf.Bytes()
			if d := time.Since(t); d < best {
				best = d
			}
		}
		fmt.Println(fmt.Sprintf("gzip%d_MBps", level), mbps(len(data), best), len(g))
		if level == 6 {
			best = time.Hour
			n := 0
			for r := 0; r < runs; r++ {
				t := time.Now()
				rd, _ := gzip.NewReader(bytes.NewReader(g))
				out, _ := io.ReadAll(rd)
				n = len(out)
				if d := time.Since(t); d < best {
					best = d
				}
			}
			fmt.Println("gunzip_MBps", mbps(len(data), best), n)
		}
	}
	total := 0
	var buf bytes.Buffer
	w, _ := gzip.NewWriterLevel(&buf, 6)
	t := time.Now()
	for i := 0; i < 20000; i++ {
		a := (i * 2048) % (len(data) - 2048)
		buf.Reset()
		w.Reset(&buf)
		w.Write(data[a : a+2048])
		w.Close()
		total += buf.Len()
	}
	fmt.Println("small_ns", time.Since(t).Nanoseconds()/20000, total)
}
