// Minimal HTTP/1.1 keep-alive load generator: N connections, each sending one
// request at a time; reports requests/second and latency percentiles.
package main

import (
	"bufio"
	"flag"
	"fmt"
	"net"
	"os"
	"sort"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"time"
)

func main() {
	addr := flag.String("addr", "127.0.0.1:8080", "host:port")
	paths := flag.String("paths", "/", "comma-separated paths, cycled")
	conns := flag.Int("c", 128, "connections")
	dur := flag.Duration("d", 5*time.Second, "duration")
	flag.Parse()
	ps := strings.Split(*paths, ",")
	reqs := make([][]byte, len(ps))
	for i, p := range ps {
		reqs[i] = []byte("GET " + p + " HTTP/1.1\r\nHost: localhost\r\nUser-Agent: load\r\nAccept: */*\r\n\r\n")
	}
	var total, errs int64
	var mu sync.Mutex
	var lat []time.Duration
	deadline := time.Now().Add(*dur)
	var wg sync.WaitGroup
	for c := 0; c < *conns; c++ {
		wg.Add(1)
		go func(c int) {
			defer wg.Done()
			conn, err := net.Dial("tcp", *addr)
			if err != nil {
				atomic.AddInt64(&errs, 1)
				return
			}
			defer conn.Close()
			rd := bufio.NewReaderSize(conn, 65536)
			local := make([]time.Duration, 0, 1<<16)
			for i := c; time.Now().Before(deadline); i++ {
				t0 := time.Now()
				if _, err := conn.Write(reqs[i%len(reqs)]); err != nil {
					atomic.AddInt64(&errs, 1)
					return
				}
				clen := -1
				chunked := false
				line, err := rd.ReadString('\n')
				if err != nil || !strings.HasPrefix(line, "HTTP/1.1 ") {
					atomic.AddInt64(&errs, 1)
					return
				}
				for {
					h, err := rd.ReadString('\n')
					if err != nil {
						atomic.AddInt64(&errs, 1)
						return
					}
					if h == "\r\n" {
						break
					}
					lh := strings.ToLower(h)
					if strings.HasPrefix(lh, "content-length:") {
						clen, _ = strconv.Atoi(strings.TrimSpace(h[15:]))
					} else if strings.HasPrefix(lh, "transfer-encoding:") && strings.Contains(lh, "chunked") {
						chunked = true
					}
				}
				if chunked {
					for {
						sz, _ := rd.ReadString('\n')
						n, _ := strconv.ParseInt(strings.TrimSpace(sz), 16, 64)
						rd.Discard(int(n) + 2)
						if n == 0 {
							break
						}
					}
				} else if clen > 0 {
					rd.Discard(clen)
				}
				local = append(local, time.Since(t0))
			}
			atomic.AddInt64(&total, int64(len(local)))
			mu.Lock()
			lat = append(lat, local...)
			mu.Unlock()
		}(c)
	}
	wg.Wait()
	sort.Slice(lat, func(a, b int) bool { return lat[a] < lat[b] })
	pct := func(p float64) time.Duration {
		if len(lat) == 0 {
			return 0
		}
		return lat[int(float64(len(lat)-1)*p)]
	}
	fmt.Printf("%.0f req/s  p50 %v  p99 %v  errors %d\n", float64(total)/dur.Seconds(), pct(0.5), pct(0.99), errs)
	if errs > 0 {
		os.Exit(1)
	}
}
