//go:build ignore

// TLS client benchmark (GOMAXPROCS=1): new connection per request (handshake cost),
// sequential keep-alive requests, and 50 concurrent keep-alive clients.
package main

import (
	"crypto/tls"
	"crypto/x509"
	"fmt"
	"io"
	"net/http"
	"os"
	"sync"
	"time"
)

func main() {
	url := "https://localhost:" + os.Args[1] + "/"
	pem, _ := os.ReadFile("../ca.pem")
	roots := x509.NewCertPool()
	roots.AppendCertsFromPEM(pem)
	mk := func(keep bool) *http.Client {
		return &http.Client{Transport: &http.Transport{TLSClientConfig: &tls.Config{RootCAs: roots},
			DisableKeepAlives: !keep, MaxIdleConnsPerHost: 100, ForceAttemptHTTP2: false,
			TLSNextProto: map[string]func(string, *tls.Conn) http.RoundTripper{}}}
	}
	get := func(c *http.Client) {
		r, err := c.Get(url)
		if err != nil {
			panic(err)
		}
		io.ReadAll(r.Body)
		r.Body.Close()
	}
	c := mk(false)
	t := time.Now()
	for i := 0; i < 500; i++ {
		get(c)
	}
	fmt.Printf("handshake_rps %d\n", int(500/time.Since(t).Seconds()))
	c = mk(true)
	t = time.Now()
	for i := 0; i < 20000; i++ {
		get(c)
	}
	fmt.Printf("keepalive_rps %d\n", int(20000/time.Since(t).Seconds()))
	t = time.Now()
	var wg sync.WaitGroup
	for w := 0; w < 50; w++ {
		wg.Add(1)
		go func() {
			for i := 0; i < 400; i++ {
				get(c)
			}
			wg.Done()
		}()
	}
	wg.Wait()
	fmt.Printf("concurrent50_rps %d\n", int(20000/time.Since(t).Seconds()))
}
