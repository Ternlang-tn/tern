//go:build ignore

// Path handling: the same work as bench/std/tern/path.tn.
package main

import (
	"fmt"
	"os"
	"path"
	"path/filepath"
	"strings"
	"time"

	"github.com/bmatcuk/doublestar/v4"
)

func paths(n int) []string {
	words := []string{"alpha", "beta", "gamma", "delta", "src", "lib", "test", "docs"}
	exts := []string{".tn", ".tar.gz", "", ".md"}
	var x int64 = 12345
	out := make([]string, 0, n)
	next := func() int64 {
		x = x*6364136223846793005 + 1442695040888963407
		return int64(uint64(x)>>33) & 0x7fffffff
	}
	for i := 0; i < n; i++ {
		v := next()
		depth := 2 + v%6
		dirty := (v/16)%4 == 0
		var b strings.Builder
		if (v/8)%2 == 0 {
			b.WriteString("/")
		}
		for d := int64(0); d < depth; d++ {
			v = next()
			if d > 0 {
				b.WriteString("/")
			}
			if dirty {
				switch v % 7 {
				case 0:
					b.WriteString("./")
				case 1:
					b.WriteString("../")
				case 2:
					b.WriteString("/")
				}
			}
			b.WriteString(words[(v/8)%8])
			fmt.Fprint(&b, (v/64)%100)
		}
		v = next()
		b.WriteString(exts[v%4])
		if dirty && v%3 == 0 {
			b.WriteString("/")
		}
		out = append(out, b.String())
	}
	return out
}

func ns(n int, dt time.Duration) int64 { return dt.Nanoseconds() / int64(n) }

func stem(p string) string {
	b := path.Base(p)
	return b[:len(b)-len(path.Ext(b))]
}

func main() {
	n := 1000000
	ps := paths(n)
	runs := 3
	var cs []string
	sum := 0
	t := time.Now()
	for r := 0; r < runs; r++ {
		out := make([]string, 0, 16)
		for _, p := range ps {
			c := path.Clean(p)
			sum += len(c)
			out = append(out, c)
		}
		cs = out
	}
	fmt.Println("clean_ns", ns(n*runs, time.Since(t)), sum)
	sum = 0
	t = time.Now()
	for r := 0; r < runs; r++ {
		for _, p := range cs {
			sum += len(path.Dir(p)) + len(path.Base(p)) + len(path.Ext(p)) + len(stem(p))
		}
	}
	fmt.Println("split_ns", ns(n*runs, time.Since(t)), sum)
	sum = 0
	t = time.Now()
	for r := 0; r < runs; r++ {
		for i := 0; i < n; i++ {
			sum += len(path.Join(cs[i], strings.TrimPrefix(cs[(i+1)%n], "/")))
		}
	}
	fmt.Println("join_ns", ns(n*runs, time.Since(t)), sum)
	sum = 0
	t = time.Now()
	for r := 0; r < runs; r++ {
		for i := 0; i < n; i++ {
			if x, err := filepath.Rel(cs[i], cs[(i*7+3)%n]); err == nil {
				sum += len(x)
			}
		}
	}
	fmt.Println("rel_ns", ns(n*runs, time.Since(t)), sum)
	pats := []string{"*.tn", "src*.*", "[a-d]*[0-9].md", "*a*l*0*"}
	names := make([]string, 0, n)
	for _, p := range cs {
		names = append(names, path.Base(p))
	}
	sum = 0
	t = time.Now()
	for r := 0; r < runs; r++ {
		for _, pat := range pats {
			for _, s := range names {
				if ok, _ := path.Match(pat, s); ok {
					sum++
				}
			}
		}
	}
	fmt.Println("match_ns", ns(n*runs*len(pats), time.Since(t)), sum)
	root, _ := os.MkdirTemp("", "pathbench")
	for i := 0; i < 20000; i++ {
		d := fmt.Sprintf("%s/d%d/e%d", root, i%50, (i/50)%20)
		if i < 1000 {
			os.MkdirAll(d, 0o755)
		}
		ext := ".md"
		if i%3 != 0 {
			ext = ".tn"
		}
		os.WriteFile(fmt.Sprintf("%s/f%d%s", d, i, ext), nil, 0o644)
	}
	best := time.Hour
	count := 0
	for r := 0; r < 5; r++ {
		t = time.Now()
		m, _ := doublestar.FilepathGlob(root + "/**/*.tn")
		dt := time.Since(t)
		count = len(m)
		if dt < best {
			best = dt
		}
	}
	fmt.Println("glob_ms", best.Microseconds()/100, count)
	os.RemoveAll(root)
}
