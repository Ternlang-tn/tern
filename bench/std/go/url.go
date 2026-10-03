//go:build ignore

// URL handling: the same work as bench/std/tern/url.tn, with net/url.
package main

import (
	"fmt"
	"net/url"
	"strconv"
	"strings"
	"time"
)

func urls(n int) []string {
	hosts := []string{"example.com", "api.example.com", "localhost", "cdn.x.dev", "[::1]", "10.0.0.7"}
	words := []string{"users", "orders", "a b", "items", "search", "v2", "caf%C3%A9", "docs"}
	keys := []string{"q", "page", "sort", "tag", "id"}
	var x int64 = 99
	next := func() int64 {
		x = x*6364136223846793005 + 1442695040888963407
		return int64(uint64(x)>>33) & 0x7fffffff
	}
	out := make([]string, 0, n)
	for i := 0; i < n; i++ {
		v := next()
		var b strings.Builder
		if v%2 == 0 {
			b.WriteString("http://")
		} else {
			b.WriteString("https://")
		}
		if v%11 == 0 {
			b.WriteString("ada:pw@")
		}
		b.WriteString(hosts[(v/2)%6])
		if v%5 == 0 {
			b.WriteString(":" + strconv.FormatInt(8000+v%1000, 10))
		}
		depth := 1 + (v/16)%4
		for d := int64(0); d < depth; d++ {
			w := next()
			b.WriteString("/" + strings.ReplaceAll(words[w%8], " ", "%20") + strconv.FormatInt(w%100, 10))
		}
		nq := (v / 64) % 4
		for k := int64(0); k < nq; k++ {
			w := next()
			if k > 0 {
				b.WriteString("&")
			} else {
				b.WriteString("?")
			}
			b.WriteString(keys[w%5] + "=" + strings.ReplaceAll(words[(w/8)%8], " ", "+") + strconv.FormatInt(w%1000, 10))
		}
		if v%7 == 0 {
			b.WriteString("#section-" + strconv.FormatInt(v%10, 10))
		}
		out = append(out, b.String())
	}
	return out
}

func ns(n int, dt time.Duration) int64 { return dt.Nanoseconds() / int64(n) }

func main() {
	n := 1000000
	raw := urls(n)
	runs := 3
	var parsed []*url.URL
	sum := 0
	t := time.Now()
	for r := 0; r < runs; r++ {
		out := make([]*url.URL, 0, 16)
		for _, s := range raw {
			u, err := url.Parse(s)
			if err != nil {
				sum--
				continue
			}
			p, _ := strconv.Atoi(u.Port())
			sum += len(u.Hostname()) + len(u.Path) + len(u.RawQuery) + p
			out = append(out, u)
		}
		parsed = out
	}
	fmt.Println("parse_ns", ns(n*runs, time.Since(t)), sum)
	sum = 0
	t = time.Now()
	for r := 0; r < runs; r++ {
		for _, u := range parsed {
			sum += len(u.String())
		}
	}
	fmt.Println("format_ns", ns(n*runs, time.Since(t)), sum)
	refs := []string{"../up", "next?page=2", "/abs/path", "#frag", "./a/./b/../c"}
	sum = 0
	t = time.Now()
	for r := 0; r < runs; r++ {
		for i, u := range parsed {
			ref, _ := url.Parse(refs[i%5])
			sum += len(u.ResolveReference(ref).String())
		}
	}
	fmt.Println("resolve_ns", ns(n*runs, time.Since(t)), sum)
	sum = 0
	t = time.Now()
	for r := 0; r < runs; r++ {
		for _, u := range parsed {
			q := u.Query()
			for _, vs := range q {
				sum += len(vs)
				for _, v := range vs {
					sum += len(v)
				}
			}
		}
	}
	fmt.Println("query_ns", ns(n*runs, time.Since(t)), sum)
	sum = 0
	t = time.Now()
	for r := 0; r < runs; r++ {
		for _, u := range parsed {
			e := url.QueryEscape(u.Path)
			d, _ := url.QueryUnescape(e)
			sum += len(e) + len(d)
		}
	}
	fmt.Println("escape_ns", ns(n*runs, time.Since(t)), sum)
}
