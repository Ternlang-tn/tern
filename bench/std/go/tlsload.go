//go:build ignore

// HTTPS load generator for the TLS server benchmark: `tlsload URL MODE CONNS SECONDS`.
// MODE keepalive: CONNS connections, each sending GETs one after another; MODE handshake:
// CONNS workers, each opening a new TLS connection per request (full handshakes: Go's client
// doesn't resume sessions unless asked). Prints requests/s and the p99 latency in ms.
// An optional 5th argument RATE makes it open-loop: RATE requests/s in all, spread evenly
// over the CONNS workers, each latency counted from when its request was due (so a stalled
// server's queueing shows up in p99 instead of slowing the sender down).
package main

import (
	"crypto/tls"
	"crypto/x509"
	"fmt"
	"io"
	"net/http"
	"os"
	"sort"
	"strconv"
	"sync"
	"time"
)

func main() {
	url, mode := os.Args[1], os.Args[2]
	conns, _ := strconv.Atoi(os.Args[3])
	secs, _ := strconv.Atoi(os.Args[4])
	rate := 0.0
	if len(os.Args) > 5 {
		rate, _ = strconv.ParseFloat(os.Args[5], 64)
	}
	pem, _ := os.ReadFile("../ca.pem")
	roots := x509.NewCertPool()
	roots.AppendCertsFromPEM(pem)
	cfg := &tls.Config{RootCAs: roots, MinVersion: tls.VersionTLS13}
	deadline := time.Now().Add(time.Duration(secs) * time.Second)
	var mu sync.Mutex
	var lat []time.Duration
	var wg sync.WaitGroup
	errs := 0
	for i := 0; i < conns; i++ {
		wg.Add(1)
		go func(i int) {
			defer wg.Done()
			var gap time.Duration
			next := time.Now()
			if rate > 0 {
				gap = time.Duration(float64(conns) / rate * float64(time.Second))
				next = next.Add(gap * time.Duration(i) / time.Duration(conns))
			}
			tr := &http.Transport{TLSClientConfig: cfg, DisableKeepAlives: mode == "handshake", MaxIdleConnsPerHost: 1,
				TLSNextProto: map[string]func(string, *tls.Conn) http.RoundTripper{}}
			c := &http.Client{Transport: tr}
			var mine []time.Duration
			for time.Now().Before(deadline) {
				t := time.Now()
				if rate > 0 {
					if d := time.Until(next); d > 0 {
						time.Sleep(d)
					}
					t = next
					next = next.Add(gap)
					if !t.Before(deadline) {
						break
					}
				}
				r, err := c.Get(url)
				if err != nil {
					mu.Lock()
					errs++
					mu.Unlock()
					continue
				}
				io.ReadAll(r.Body)
				r.Body.Close()
				mine = append(mine, time.Since(t))
			}
			mu.Lock()
			lat = append(lat, mine...)
			mu.Unlock()
		}(i)
	}
	wg.Wait()
	sort.Slice(lat, func(a, b int) bool { return lat[a] < lat[b] })
	p99 := 0.0
	if len(lat) > 0 {
		p99 = float64(lat[len(lat)*99/100].Microseconds()) / 1000
	}
	fmt.Printf("%s_rps %d\n%s_p99_ms %.2f\nerrors %d\n", mode, len(lat)/secs, mode, p99, errs)
}
