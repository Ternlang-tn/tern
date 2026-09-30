package main

import (
	"fmt"
	"os"
	"path/filepath"
	"strconv"
	"sync"
	"time"

	"github.com/evanw/esbuild/pkg/api"
)

func min1(src string) string {
	r := api.Transform(src, api.TransformOptions{MinifyWhitespace: true, LegalComments: api.LegalCommentsNone})
	if len(r.Errors) > 0 {
		panic(r.Errors[0].Text)
	}
	return string(r.Code)
}

func main() {
	if os.Args[1] == "--many" {
		out := os.Args[2]
		files := os.Args[3:]
		var wg sync.WaitGroup
		for k, f := range files {
			wg.Add(1)
			go func(k int, f string) {
				defer wg.Done()
				b, _ := os.ReadFile(f)
				os.WriteFile(filepath.Join(out, strconv.Itoa(k)+".js"), []byte(min1(string(b))), 0o644)
			}(k, f)
		}
		wg.Wait()
		return
	}
	reps, _ := strconv.Atoi(os.Args[1])
	for _, f := range os.Args[2:] {
		b, _ := os.ReadFile(f)
		src := string(b)
		best := time.Duration(1 << 62)
		size := 0
		for r := 0; r < reps; r++ {
			t0 := time.Now()
			o := min1(src)
			if d := time.Since(t0); d < best {
				best = d
			}
			size = len(o)
		}
		fmt.Printf("esbuild-go\t%s\t%d\t%d\t%.2fms\t%d MB/s\n", filepath.Base(f), len(src), size, float64(best.Microseconds())/1000, int(float64(len(src))/best.Seconds()/1e6))
	}
}
