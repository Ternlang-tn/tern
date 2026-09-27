// Expert Go: batch items into chunks, one goroutine per chunk.
package main

import (
	"fmt"
	"runtime"
	"sync"
)

func collatz(n int64) int64 {
	var steps int64
	for n != 1 {
		if n%2 == 0 {
			n /= 2
		} else {
			n = 3*n + 1
		}
		steps++
	}
	return steps
}

func main() {
	const n = 2000000
	out := make([]int64, n)
	chunks := runtime.NumCPU() * 8
	var wg sync.WaitGroup
	wg.Add(chunks)
	for c := 0; c < chunks; c++ {
		go func(lo, hi int) {
			for i := lo; i < hi; i++ {
				out[i] = collatz(int64(i + 1))
			}
			wg.Done()
		}(n*c/chunks, n*(c+1)/chunks)
	}
	wg.Wait()
	var total int64
	for _, v := range out {
		total += v
	}
	fmt.Println(total)
}
