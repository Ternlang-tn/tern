package main

import (
	"fmt"
	"os"
	"slices"
)

const N = 10000000

func main() {
	mode := os.Args[1]
	xs := make([]int64, 0)
	var s uint64 = 12345
	for i := 0; i < N; i++ {
		s = s*6364136223846793005 + 1442695040888963407
		xs = append(xs, int64(s>>33)%1000000)
	}
	fs := make([]float64, 0, N)
	for _, x := range xs {
		fs = append(fs, float64(x)*0.5)
	}
	var t int64
	var tf float64
	switch mode {
	case "sumi":
		for r := 0; r < 200; r++ {
			xs[r] = int64(r)
			var a int64
			for _, x := range xs {
				a += x
			}
			t += a
		}
	case "sumf":
		for r := 0; r < 200; r++ {
			fs[r] = float64(r)
			var a float64
			for _, x := range fs {
				a += x
			}
			tf += a
		}
	case "maxi":
		for r := 0; r < 200; r++ {
			xs[r] = int64(2000000 + r)
			t += slices.Max(xs) + slices.Min(xs)
		}
	case "maxf":
		for r := 0; r < 200; r++ {
			fs[r] = 2000000.0 + float64(r)
			tf += slices.Max(fs) + slices.Min(fs)
		}
	case "sorted":
		for r := 0; r < 5; r++ {
			xs[r] = int64(r)
			ys := slices.Clone(xs)
			slices.Sort(ys)
			t += ys[N/2] + ys[r]
		}
	case "reversed":
		for r := 0; r < 20; r++ {
			xs[r] = int64(r)
			ys := slices.Clone(xs)
			slices.Reverse(ys)
			t += ys[r] + ys[N-1-r]
		}
	case "reversed_small":
		small := slices.Clone(xs[:1000])
		for r := 0; r < 200000; r++ {
			small[r%1000] = int64(r)
			ys := slices.Clone(small)
			slices.Reverse(ys)
			t += ys[r%1000]
		}
	}
	fmt.Println(t, tf)
}
