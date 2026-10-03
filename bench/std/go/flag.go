//go:build ignore

// Command-line parsing: the same work as bench/std/tern/flag.tn, with the standard flag package
// (no short-flag bundling or enums there: -v is its own flag and mode is checked by hand).
package main

import (
	"flag"
	"fmt"
	"io"
	"strings"
	"time"
)

type tags []string

func (t *tags) String() string     { return strings.Join(*t, ",") }
func (t *tags) Set(v string) error { *t = append(*t, v); return nil }

type opts struct {
	port    int
	host    string
	rate    float64
	verbose bool
	quiet   bool
	tag     tags
	config  string
	mode    string
}

func parse(argv []string) (opts, []string, error) {
	o := opts{}
	fs := flag.NewFlagSet("bench", flag.ContinueOnError)
	fs.SetOutput(io.Discard)
	fs.IntVar(&o.port, "port", 8080, "")
	fs.StringVar(&o.host, "host", "localhost", "")
	fs.Float64Var(&o.rate, "rate", 1.0, "")
	fs.BoolVar(&o.verbose, "verbose", false, "more output")
	fs.BoolVar(&o.verbose, "v", false, "more output")
	fs.BoolVar(&o.quiet, "quiet", false, "less output")
	fs.BoolVar(&o.quiet, "q", false, "less output")
	fs.Var(&o.tag, "tag", "")
	fs.StringVar(&o.config, "config", "", "")
	fs.StringVar(&o.mode, "mode", "fast", "")
	if err := fs.Parse(argv); err != nil {
		return o, nil, err
	}
	m := strings.ToLower(o.mode)
	if m != "fast" && m != "safe" {
		return o, nil, fmt.Errorf("--mode: expected fast or safe")
	}
	o.mode = m
	return o, fs.Args(), nil
}

func main() {
	// Go's flag stops at the first positional, so the positionals go last here too.
	argv := []string{"--port", "9090", "--host=example.com", "-v", "--rate", "2.5", "--tag", "a", "--tag", "b", "--config", "app.toml", "--mode", "safe", "in.txt", "out.txt"}
	n := 200000
	sum := 0
	t := time.Now()
	for i := 0; i < n; i++ {
		o, rest, _ := parse(argv)
		sum += o.port + len(o.tag) + len(rest) + len(o.host)
		if o.verbose && o.mode == "safe" {
			sum++
		}
	}
	fmt.Println("parse_ns", time.Since(t).Nanoseconds()/int64(n), sum)
}
