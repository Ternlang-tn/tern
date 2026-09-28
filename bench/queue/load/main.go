// qload: a load generator for ternq and its Go / Rust twins (they share a protocol).
//
//	qload -mode pub -producers 8 -n 200000 -size 100 -window 256
//	    publish throughput: producers connections, each keeping `window` publishes in flight
//	qload -mode e2e -producers 8 -consumers 8 -n 200000 -prefetch 256
//	    publish -> consume -> ack throughput (every message acked)
//	qload -mode lat -rate 20000 -seconds 5
//	    one producer at a fixed rate, one consumer: publish-to-delivery latency percentiles
//	qload -mode fill -n 1000000 -batch 1000
//	    publish n messages in batches (for the recovery test)
//	qload -mode ping
//	    wait until the broker answers; prints how long that took
//
// Output is one line of `key=value` pairs for bench/queue/run.tn.
package main

import (
	"bufio"
	"bytes"
	"encoding/binary"
	"flag"
	"fmt"
	"io"
	"net"
	"os"
	"sort"
	"strconv"
	"sync"
	"sync/atomic"
	"time"
)

var (
	addr      = flag.String("addr", "127.0.0.1:7070", "broker address")
	mode      = flag.String("mode", "pub", "pub | e2e | lat | fill | ping | stop")
	producers = flag.Int("producers", 1, "")
	consumers = flag.Int("consumers", 1, "")
	n         = flag.Int("n", 100000, "messages in total")
	size      = flag.Int("size", 100, "body bytes")
	window    = flag.Int("window", 256, "publishes in flight per producer")
	prefetch  = flag.Int("prefetch", 256, "")
	batch     = flag.Int("batch", 1, "messages per publish frame (B frames when > 1)")
	queue     = flag.String("queue", "bench", "")
	queues    = flag.Int("queues", 1, "spread producers over this many queues (queue.0 ...)")
	rate      = flag.Int("rate", 10000, "messages per second (lat)")
	seconds   = flag.Float64("seconds", 5, "(lat)")
)

func dial() net.Conn {
	c, err := net.Dial("tcp", *addr)
	if err != nil {
		fmt.Fprintln(os.Stderr, "qload:", err)
		os.Exit(1)
	}
	c.(*net.TCPConn).SetNoDelay(true)
	return c
}

func readInt(s []byte, pos *int) int64 {
	p := *pos
	for p < len(s) && s[p] == ' ' {
		p++
	}
	v := int64(0)
	for p < len(s) && s[p] >= '0' && s[p] <= '9' {
		v = v*10 + int64(s[p]-'0')
		p++
	}
	*pos = p
	return v
}

func qname(i int) string {
	if *queues <= 1 {
		return *queue
	}
	return fmt.Sprintf("%s.%d", *queue, i%*queues)
}

// publish count messages on one connection with `window` frames in flight
func producer(idx, count int, body []byte, stamp bool, done *int64) {
	c := dial()
	defer c.Close()
	w := bufio.NewWriterSize(c, 256*1024)
	r := bufio.NewReaderSize(c, 64*1024)
	per := *batch
	frames := (count + per - 1) / per
	sem := make(chan struct{}, *window)
	fin := make(chan struct{})
	go func() {
		for i := 0; i < frames; i++ {
			line, err := r.ReadSlice('\n')
			if err != nil {
				fmt.Fprintln(os.Stderr, "qload: producer read:", err)
				os.Exit(1)
			}
			if line[0] != 'K' {
				fmt.Fprintf(os.Stderr, "qload: got %q\n", line)
				os.Exit(1)
			}
			<-sem
		}
		close(fin)
	}()
	q := qname(idx)
	sent := 0
	var hdr []byte
	for f := 0; f < frames; f++ {
		k := per
		if count-sent < k {
			k = count - sent
		}
		select {
		case sem <- struct{}{}:
		default:
			w.Flush()
			sem <- struct{}{}
		}
		if stamp {
			binary.LittleEndian.PutUint64(body, uint64(time.Now().UnixNano()))
		}
		hdr = hdr[:0]
		if k == 1 && per == 1 {
			hdr = fmt.Appendf(hdr, "P %d %s 0 %d\n", f, q, len(body))
			w.Write(hdr)
			w.Write(body)
		} else {
			hdr = fmt.Appendf(hdr, "B %d %s 0 %d", f, q, k)
			for i := 0; i < k; i++ {
				hdr = fmt.Appendf(hdr, " %d", len(body))
			}
			hdr = append(hdr, '\n')
			w.Write(hdr)
			for i := 0; i < k; i++ {
				w.Write(body)
			}
		}
		sent += k
		if len(sem) < *window/2 || f == frames-1 {
			w.Flush()
		}
	}
	w.Flush()
	<-fin
	atomic.AddInt64(done, int64(count))
}

// consume until `total` messages were received by all consumers together; acks each burst
func consumer(total int64, got *int64, lat *[]int64, mu *sync.Mutex, stop chan struct{}) {
	c := dial()
	defer c.Close()
	w := bufio.NewWriterSize(c, 64*1024)
	r := bufio.NewReaderSize(c, 256*1024)
	fmt.Fprintf(w, "S 1 %s g %d\n", *queue, *prefetch)
	w.Flush()
	var acks []byte
	var mylat []int64
	body := make([]byte, 0, 4096)
	for atomic.LoadInt64(got) < total {
		line, err := r.ReadSlice('\n')
		if err != nil {
			break
		}
		if line[0] != 'M' {
			continue
		}
		pos := 1
		readInt(line, &pos)
		seq := readInt(line, &pos)
		readInt(line, &pos)
		ln := int(readInt(line, &pos))
		if cap(body) < ln {
			body = make([]byte, ln)
		}
		body = body[:ln]
		if _, err := io.ReadFull(r, body); err != nil {
			break
		}
		if lat != nil && ln >= 8 {
			mylat = append(mylat, time.Now().UnixNano()-int64(binary.LittleEndian.Uint64(body)))
		}
		if len(acks) == 0 {
			acks = append(acks, "A 1"...)
		}
		acks = append(acks, ' ')
		acks = strconv.AppendInt(acks, seq, 10)
		atomic.AddInt64(got, 1)
		if r.Buffered() == 0 || len(acks) > 4000 {
			acks = append(acks, '\n')
			w.Write(acks)
			w.Flush()
			acks = acks[:0]
		}
	}
	if len(acks) > 0 {
		w.Write(append(acks, '\n'))
		w.Flush()
	}
	if lat != nil {
		mu.Lock()
		*lat = append(*lat, mylat...)
		mu.Unlock()
	}
	w.WriteString("Q\n")
	w.Flush()
	io.Copy(io.Discard, r)
}

func body() []byte {
	b := make([]byte, *size)
	for i := range b {
		b[i] = byte('a' + i%26)
	}
	return b
}

func runPub() {
	var done int64
	var wg sync.WaitGroup
	t0 := time.Now()
	for p := 0; p < *producers; p++ {
		cnt := *n / *producers
		if p < *n%*producers {
			cnt++
		}
		wg.Add(1)
		go func(p, cnt int) { defer wg.Done(); producer(p, cnt, body(), false, &done) }(p, cnt)
	}
	wg.Wait()
	dt := time.Since(t0).Seconds()
	fmt.Printf("msgs=%d secs=%.3f rate=%.0f\n", done, dt, float64(done)/dt)
}

func runE2E() {
	var done, got int64
	var wg, cg sync.WaitGroup
	var mu sync.Mutex
	stop := make(chan struct{})
	t0 := time.Now()
	for i := 0; i < *consumers; i++ {
		cg.Add(1)
		go func() { defer cg.Done(); consumer(int64(*n), &got, nil, &mu, stop) }()
	}
	for p := 0; p < *producers; p++ {
		cnt := *n / *producers
		if p < *n%*producers {
			cnt++
		}
		wg.Add(1)
		go func(p, cnt int) { defer wg.Done(); producer(p, cnt, body(), false, &done) }(p, cnt)
	}
	wg.Wait()
	for atomic.LoadInt64(&got) < int64(*n) {
		time.Sleep(time.Millisecond)
	}
	dt := time.Since(t0).Seconds()
	close(stop)
	fmt.Printf("msgs=%d secs=%.3f rate=%.0f\n", got, dt, float64(got)/dt)
}

func runLat() {
	total := int(float64(*rate) * *seconds)
	var got int64
	var mu sync.Mutex
	var lat []int64
	stop := make(chan struct{})
	cdone := make(chan struct{})
	go func() { consumer(int64(total), &got, &lat, &mu, stop); close(cdone) }()
	time.Sleep(100 * time.Millisecond)
	c := dial()
	w := bufio.NewWriter(c)
	r := bufio.NewReader(c)
	go func() {
		for i := 0; i < total; i++ {
			if _, err := r.ReadSlice('\n'); err != nil {
				return
			}
		}
	}()
	b := body()
	t0 := time.Now()
	interval := time.Second / time.Duration(*rate)
	var hdr []byte
	for i := 0; i < total; i++ {
		due := t0.Add(time.Duration(i) * interval)
		if d := time.Until(due); d > 0 {
			w.Flush()
			if d > 200*time.Microsecond {
				time.Sleep(d - 100*time.Microsecond)
			}
			for time.Now().Before(due) {
			}
		}
		binary.LittleEndian.PutUint64(b, uint64(time.Now().UnixNano()))
		hdr = fmt.Appendf(hdr[:0], "P %d %s 0 %d\n", i, *queue, len(b))
		w.Write(hdr)
		w.Write(b)
		w.Flush()
	}
	select {
	case <-cdone:
	case <-time.After(10 * time.Second):
	}
	mu.Lock()
	defer mu.Unlock()
	sort.Slice(lat, func(i, j int) bool { return lat[i] < lat[j] })
	pct := func(p float64) float64 {
		if len(lat) == 0 {
			return 0
		}
		return float64(lat[int(p*float64(len(lat)-1))]) / 1e3
	}
	fmt.Printf("msgs=%d p50_us=%.0f p99_us=%.0f p999_us=%.0f max_us=%.0f\n", len(lat), pct(0.5), pct(0.99), pct(0.999), pct(1))
	c.Close()
}

func runPing() {
	t0 := time.Now()
	for {
		if time.Since(t0) > 60*time.Second {
			fmt.Fprintln(os.Stderr, "qload: the broker didn't answer within 60s")
			os.Exit(1)
		}
		c, err := net.Dial("tcp", *addr)
		if err == nil {
			c.Write([]byte("H 1\n"))
			line, err := bufio.NewReader(c).ReadSlice('\n')
			c.Close()
			if err == nil && bytes.HasPrefix(line, []byte("K 1")) {
				break
			}
		}
		time.Sleep(time.Millisecond)
	}
	fmt.Printf("ms=%.1f\n", float64(time.Since(t0).Microseconds())/1000)
}

func main() {
	flag.Parse()
	switch *mode {
	case "pub", "fill":
		runPub()
	case "e2e":
		runE2E()
	case "lat":
		runLat()
	case "ping":
		runPing()
	case "check":
		runCheck()
	case "stats":
		c := dial()
		fmt.Fprintf(c, "T 1 %s\n", *queue)
		r := bufio.NewReader(c)
		line, _ := r.ReadSlice('\n')
		pos := 4
		k := readInt(line, &pos)
		b := make([]byte, k)
		io.ReadFull(r, b)
		fmt.Println(string(b))
		c.Close()
	case "stop":
		c := dial()
		c.Write([]byte("X\n"))
		time.Sleep(50 * time.Millisecond)
		c.Close()
	default:
		fmt.Println("unknown mode")
		os.Exit(2)
	}
}

// check: a Go client end to end: publish n numbered messages, consume them in a group
// of 4 consumers acking each, and verify every number arrived
func runCheck() {
	q := fmt.Sprintf("check-go-%d", time.Now().UnixNano())
	total := *n
	seen := make([]int32, total)
	var got int64
	var wg sync.WaitGroup
	t0 := time.Now()
	for i := 0; i < 4; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			c := dial()
			defer c.Close()
			w := bufio.NewWriter(c)
			r := bufio.NewReader(c)
			fmt.Fprintf(w, "S 1 %s g 128\n", q)
			w.Flush()
			for atomic.LoadInt64(&got) < int64(total) {
				c.SetReadDeadline(time.Now().Add(200 * time.Millisecond))
				line, err := r.ReadSlice('\n')
				if err != nil {
					continue
				}
				pos := 1
				readInt(line, &pos)
				seq := readInt(line, &pos)
				readInt(line, &pos)
				b := make([]byte, readInt(line, &pos))
				c.SetReadDeadline(time.Time{})
				io.ReadFull(r, b)
				k, _ := strconv.Atoi(string(b[4:]))
				atomic.AddInt32(&seen[k], 1)
				atomic.AddInt64(&got, 1)
				fmt.Fprintf(w, "A 1 %d\n", seq)
				if r.Buffered() == 0 {
					w.Flush()
				}
			}
			w.Flush()
		}()
	}
	c := dial()
	w := bufio.NewWriter(c)
	r := bufio.NewReader(c)
	done := make(chan int)
	go func() {
		ok := 0
		for i := 0; i < total; i++ {
			if line, err := r.ReadSlice('\n'); err == nil && line[0] == 'K' {
				ok++
			}
		}
		done <- ok
	}()
	for i := 0; i < total; i++ {
		b := fmt.Sprintf("msg-%d", i)
		fmt.Fprintf(w, "P %d %s 0 %d\n%s", i, q, len(b), b)
	}
	w.Flush()
	acked := <-done
	t1 := time.Since(t0)
	wg.Wait()
	missing, dups := 0, 0
	for _, v := range seen {
		if v == 0 {
			missing++
		} else if v > 1 {
			dups += int(v) - 1
		}
	}
	fmt.Printf("published %d/%d in %d ms; consumed and acked all in %d ms; missing %d, redelivered %d\n",
		acked, total, t1.Milliseconds(), time.Since(t0).Milliseconds(), missing, dups)
	c.Close()
	if missing > 0 || acked != total {
		os.Exit(1)
	}
}
