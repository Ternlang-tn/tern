// bench/web2 load generator.
//   -mode http: N keep-alive connections, one request at a time each (GET, or POST with -body)
//   -mode ws:   N WebSocket connections, each sends a message and waits for its echo
//   -mode sse:  N event-stream subscribers; then POST /publish?n=M and time until every
//               subscriber has all M events
//   -rate R:    (http mode) open loop, wrk2-style: requests are scheduled at a constant R per
//               second in total (each connection sends on its own fixed schedule, whatever the
//               server does), and latency is measured from when a request was *due*, not when
//               it was sent, so a stalled server can't hide its queueing (no coordinated
//               omission). Prints p50/p99/p99.9/max and the rate actually achieved.
// Prints: "<rate> <unit>  p50 <d>  p99 <d>  errors <n>"
package main

import (
	"bufio"
	"crypto/rand"
	"encoding/binary"
	"flag"
	"fmt"
	"io"
	"net"
	"os"
	"sort"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"time"
)

var (
	addr  = flag.String("addr", "127.0.0.1:8080", "host:port")
	mode  = flag.String("mode", "http", "http | ws | sse")
	paths = flag.String("paths", "/", "comma-separated paths, cycled")
	body  = flag.String("body", "", "POST this body (JSON)")
	conns = flag.Int("c", 128, "connections")
	dur   = flag.Duration("d", 5*time.Second, "duration")
	size  = flag.Int("size", 64, "ws message size")
	nmsg  = flag.Int("n", 2000, "sse messages")
	orate = flag.Float64("rate", 0, "open-loop target rate in req/s (http mode; 0 = closed loop)")
)

var total, errs int64
var mu sync.Mutex
var lat []time.Duration

func report(unit string, secs float64) {
	sort.Slice(lat, func(a, b int) bool { return lat[a] < lat[b] })
	pct := func(p float64) time.Duration {
		if len(lat) == 0 {
			return 0
		}
		return lat[int(float64(len(lat)-1)*p)]
	}
	fmt.Printf("%.0f %s  p50 %v  p99 %v  errors %d\n", float64(total)/secs, unit, pct(0.5), pct(0.99), errs)
	if errs > 0 {
		os.Exit(1)
	}
}

func readResponse(rd *bufio.Reader) bool {
	line, err := rd.ReadString('\n')
	if err != nil || !strings.HasPrefix(line, "HTTP/1.1 2") {
		return false
	}
	clen, chunked := -1, false
	for {
		h, err := rd.ReadString('\n')
		if err != nil {
			return false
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
	return true
}

func httpMode() {
	ps := strings.Split(*paths, ",")
	reqs := make([][]byte, len(ps))
	for i, p := range ps {
		if *body != "" {
			reqs[i] = []byte("POST " + p + " HTTP/1.1\r\nHost: localhost\r\nUser-Agent: load\r\nContent-Type: application/json\r\nContent-Length: " + strconv.Itoa(len(*body)) + "\r\n\r\n" + *body)
		} else {
			reqs[i] = []byte("GET " + p + " HTTP/1.1\r\nHost: localhost\r\nUser-Agent: load\r\nAccept: */*\r\n\r\n")
		}
	}
	if *orate > 0 {
		openLoop(reqs)
		return
	}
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
				if _, err := conn.Write(reqs[i%len(reqs)]); err != nil || !readResponse(rd) {
					atomic.AddInt64(&errs, 1)
					return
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
	report("req/s", dur.Seconds())
}

// openLoop: each of the connections sends on a fixed schedule (interval conns/rate, phases
// spread evenly), one request in flight per connection. A request that's due while the
// previous one is still outstanding goes out as soon as that one finishes, and its latency
// still counts from when it was due.
func openLoop(reqs [][]byte) {
	interval := time.Duration(float64(*conns) / *orate * 1e9)
	start := time.Now().Add(100 * time.Millisecond)
	deadline := start.Add(*dur)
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
			due := start.Add(interval * time.Duration(c) / time.Duration(*conns))
			for i := c; due.Before(deadline); i++ {
				// on time: sleep until due and time from the actual send (a late wake-up is the
				// generator's delay, not the server's); behind: send now, time from when it was due
				from := due
				if d := time.Until(due); d > 0 {
					time.Sleep(d)
					from = time.Now()
				}
				if _, err := conn.Write(reqs[i%len(reqs)]); err != nil || !readResponse(rd) {
					atomic.AddInt64(&errs, 1)
					return
				}
				local = append(local, time.Since(from))
				due = due.Add(interval)
			}
			atomic.AddInt64(&total, int64(len(local)))
			mu.Lock()
			lat = append(lat, local...)
			mu.Unlock()
		}(c)
	}
	wg.Wait()
	el := time.Since(start)
	sort.Slice(lat, func(a, b int) bool { return lat[a] < lat[b] })
	pct := func(p float64) time.Duration {
		if len(lat) == 0 {
			return 0
		}
		return lat[int(float64(len(lat)-1)*p)]
	}
	// achieved: requests completed per second of wall time (until the last one finished)
	fmt.Printf("%.0f req/s  target %.0f  p50 %v  p99 %v  p99.9 %v  max %v  errors %d\n",
		float64(total)/el.Seconds(), *orate, pct(0.5), pct(0.99), pct(0.999), pct(1), errs)
	if errs > 0 {
		os.Exit(1)
	}
}

func wsDial() (net.Conn, *bufio.Reader, error) {
	conn, err := net.Dial("tcp", *addr)
	if err != nil {
		return nil, nil, err
	}
	conn.Write([]byte("GET /ws HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n"))
	rd := bufio.NewReaderSize(conn, 65536)
	line, err := rd.ReadString('\n')
	if err != nil || !strings.Contains(line, " 101 ") {
		return nil, nil, fmt.Errorf("handshake: %q", line)
	}
	for {
		h, err := rd.ReadString('\n')
		if err != nil {
			return nil, nil, err
		}
		if h == "\r\n" {
			break
		}
	}
	return conn, rd, nil
}

func wsFrame(payload []byte) []byte {
	n := len(payload)
	var f []byte
	if n < 126 {
		f = []byte{0x81, byte(0x80 | n)}
	} else {
		f = []byte{0x81, 0x80 | 126, byte(n >> 8), byte(n)}
	}
	var mask [4]byte
	rand.Read(mask[:])
	f = append(f, mask[:]...)
	for i, b := range payload {
		f = append(f, b^mask[i&3])
	}
	return f
}

func wsRead(rd *bufio.Reader) (int, error) {
	var h [2]byte
	if _, err := io.ReadFull(rd, h[:]); err != nil {
		return 0, err
	}
	n := int(h[1] & 127)
	if n == 126 {
		var e [2]byte
		io.ReadFull(rd, e[:])
		n = int(binary.BigEndian.Uint16(e[:]))
	} else if n == 127 {
		var e [8]byte
		io.ReadFull(rd, e[:])
		n = int(binary.BigEndian.Uint64(e[:]))
	}
	_, err := rd.Discard(n)
	return n, err
}

func wsMode() {
	payload := []byte(strings.Repeat("x", *size))
	frame := wsFrame(payload)
	deadline := time.Now().Add(*dur)
	var wg sync.WaitGroup
	for c := 0; c < *conns; c++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			conn, rd, err := wsDial()
			if err != nil {
				atomic.AddInt64(&errs, 1)
				return
			}
			defer conn.Close()
			local := make([]time.Duration, 0, 1<<16)
			for time.Now().Before(deadline) {
				t0 := time.Now()
				if _, err := conn.Write(frame); err != nil {
					atomic.AddInt64(&errs, 1)
					return
				}
				if n, err := wsRead(rd); err != nil || n != *size {
					atomic.AddInt64(&errs, 1)
					return
				}
				local = append(local, time.Since(t0))
			}
			atomic.AddInt64(&total, int64(len(local)))
			mu.Lock()
			lat = append(lat, local...)
			mu.Unlock()
		}()
	}
	wg.Wait()
	report("msg/s", dur.Seconds())
}

func sseMode() {
	var ready, done sync.WaitGroup
	var start time.Time
	for c := 0; c < *conns; c++ {
		ready.Add(1)
		done.Add(1)
		go func() {
			defer done.Done()
			conn, err := net.Dial("tcp", *addr)
			if err != nil {
				atomic.AddInt64(&errs, 1)
				ready.Done()
				return
			}
			defer conn.Close()
			conn.Write([]byte("GET /sse HTTP/1.1\r\nHost: localhost\r\nAccept: text/event-stream\r\n\r\n"))
			rd := bufio.NewReaderSize(conn, 65536)
			for {
				h, err := rd.ReadString('\n')
				if err != nil {
					atomic.AddInt64(&errs, 1)
					ready.Done()
					return
				}
				if h == "\r\n" {
					break
				}
			}
			ready.Done()
			got := 0
			for got < *nmsg {
				line, err := rd.ReadString('\n')
				if err != nil {
					atomic.AddInt64(&errs, 1)
					return
				}
				if strings.HasPrefix(line, "data: message") {
					got++
				}
			}
			d := time.Since(start)
			atomic.AddInt64(&total, int64(got))
			mu.Lock()
			lat = append(lat, d)
			mu.Unlock()
		}()
	}
	ready.Wait()
	time.Sleep(200 * time.Millisecond) // (the servers register subscribers as their handlers start)
	start = time.Now()
	conn, err := net.Dial("tcp", *addr)
	if err != nil {
		panic(err)
	}
	conn.Write([]byte("POST /publish?n=" + strconv.Itoa(*nmsg) + " HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n"))
	done.Wait()
	el := time.Since(start)
	sort.Slice(lat, func(a, b int) bool { return lat[a] < lat[b] })
	fmt.Printf("%.0f events/s  all delivered in %v  errors %d\n", float64(total)/el.Seconds(), el.Round(time.Millisecond), errs)
	if errs > 0 {
		os.Exit(1)
	}
}

func main() {
	flag.Parse()
	switch *mode {
	case "ws":
		wsMode()
	case "sse":
		sseMode()
	default:
		httpMode()
	}
}
