// CSV throughput: the same work as bench/std/tern/csv.tn
package main

import (
	"bytes"
	"encoding/csv"
	"fmt"
	"io"
	"strconv"
	"strings"
	"time"
)

func rows(quoted bool) [][]string {
	words := []string{"alpha", "beta", "gamma", "delta", "epsilon", "zeta", "eta", "theta"}
	odd := []string{"a, b", "say \"hi\"", "two\nlines", "x,\"y\""}
	var x uint64 = 12345
	out := [][]string{}
	total := 0
	for total < 40000000 {
		row := make([]string, 0, 8)
		for j := 0; j < 8; j++ {
			x = x*6364136223846793005 + 1442695040888963407
			v := int((int64(x) >> 33) & 0x7fffffff)
			f := ""
			if j%3 == 0 {
				f = strconv.Itoa(v % 1000000)
			} else if j%3 == 1 {
				f = strconv.Itoa(v%100000) + "." + strconv.Itoa(v%100)
			} else if quoted && v%4 == 0 {
				f = odd[(v/4)%4]
			} else {
				f = words[v%8]
			}
			total += len(f) + 1
			row = append(row, f)
		}
		out = append(out, row)
	}
	return out
}

func mbps(n, bytes int, d time.Duration) int { return int(float64(n*bytes) / d.Seconds() / 1e6) }

func main() {
	runs := 5
	for _, name := range []string{"plain", "quoted"} {
		rs := rows(name == "quoted")
		text := ""
		t := time.Now()
		for r := 0; r < runs; r++ {
			var b bytes.Buffer
			w := csv.NewWriter(&b)
			w.WriteAll(rs)
			text = b.String()
		}
		fmt.Printf("%s_write_MBps %d %d\n", name, mbps(runs, len(text), time.Since(t)), len(text))
		n := 0
		t = time.Now()
		for r := 0; r < runs; r++ {
			rd := csv.NewReader(strings.NewReader(text))
			rd.ReuseRecord = true
			for {
				row, err := rd.Read()
				if err == io.EOF {
					break
				}
				if err != nil {
					panic(err)
				}
				for _, f := range row {
					n += len(f)
				}
			}
		}
		fmt.Printf("%s_stream_MBps %d %d\n", name, mbps(runs, len(text), time.Since(t)), n)
		n = 0
		t = time.Now()
		for r := 0; r < runs; r++ {
			all, err := csv.NewReader(strings.NewReader(text)).ReadAll()
			if err != nil {
				panic(err)
			}
			n += len(all)
		}
		fmt.Printf("%s_all_MBps %d %d\n", name, mbps(runs, len(text), time.Since(t)), n)
	}
}
