//go:build ignore

// The HTTPS server the tls client benchmarks talk to (bench/std/run_tls.py starts it).
package main

import (
	"net/http"
	"os"
)

func main() {
	http.HandleFunc("/", func(w http.ResponseWriter, r *http.Request) { w.Write([]byte("hello")) })
	http.ListenAndServeTLS("127.0.0.1:"+os.Args[1], "../cert.pem", "../key.pem", nil)
}
