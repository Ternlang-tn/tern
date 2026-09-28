// bench/web2: HTTP client throughput in Go (net/http): C goroutines share one pooled
// client and send GETs to a fixed server for D seconds.
package main

import (
	"fmt"
	"io"
	"net/http"
	"os"
	"strconv"
	"sync"
	"sync/atomic"
	"time"
)

func main() {
	url, conc, secs := "http://127.0.0.1:8092/plaintext", 64, 5
	if len(os.Args) > 1 {
		url = os.Args[1]
	}
	if len(os.Args) > 2 {
		conc, _ = strconv.Atoi(os.Args[2])
	}
	if len(os.Args) > 3 {
		secs, _ = strconv.Atoi(os.Args[3])
	}
	tr := &http.Transport{MaxIdleConns: conc, MaxIdleConnsPerHost: conc}
	client := &http.Client{Transport: tr}
	var total int64
	t0 := time.Now()
	deadline := t0.Add(time.Duration(secs) * time.Second)
	var wg sync.WaitGroup
	for i := 0; i < conc; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			n := int64(0)
			for time.Now().Before(deadline) {
				r, err := client.Get(url)
				if err != nil {
					panic(err)
				}
				b, _ := io.ReadAll(r.Body)
				r.Body.Close()
				if len(b) == 13 {
					n++
				}
			}
			atomic.AddInt64(&total, n)
		}()
	}
	wg.Wait()
	fmt.Printf("%.0f req/s\n", float64(total)/time.Since(t0).Seconds())
}
