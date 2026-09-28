// Echo load generator: CONNS connections, each sends a SIZE-byte message and waits for
// the echo, repeatedly, for DUR. Prints round trips per second and p99 latency (us).
package main

import (
	"flag"
	"fmt"
	"io"
	"net"
	"sort"
	"sync"
	"sync/atomic"
	"time"
)

func main() {
	addr := flag.String("addr", "127.0.0.1:9100", "server")
	conns := flag.Int("c", 256, "connections")
	size := flag.Int("size", 64, "message size")
	dur := flag.Duration("d", 5*time.Second, "duration")
	flag.Parse()
	var total int64
	var mu sync.Mutex
	var lats []int64
	var wg sync.WaitGroup
	stop := time.Now().Add(*dur)
	for i := 0; i < *conns; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			c, err := net.Dial("tcp", *addr)
			if err != nil {
				fmt.Println("dial:", err)
				return
			}
			c.(*net.TCPConn).SetNoDelay(true)
			msg := make([]byte, *size)
			buf := make([]byte, *size)
			var n int64
			local := make([]int64, 0, 1<<16)
			for time.Now().Before(stop) {
				t0 := time.Now()
				if _, err := c.Write(msg); err != nil {
					break
				}
				if _, err := io.ReadFull(c, buf); err != nil {
					break
				}
				n++
				if n%16 == 0 {
					local = append(local, time.Since(t0).Microseconds())
				}
			}
			c.Close()
			atomic.AddInt64(&total, n)
			mu.Lock()
			lats = append(lats, local...)
			mu.Unlock()
		}()
	}
	wg.Wait()
	sort.Slice(lats, func(i, j int) bool { return lats[i] < lats[j] })
	p99 := int64(0)
	if len(lats) > 0 {
		p99 = lats[len(lats)*99/100]
	}
	fmt.Printf("%.0f %d\n", float64(total)/dur.Seconds(), p99)
}
