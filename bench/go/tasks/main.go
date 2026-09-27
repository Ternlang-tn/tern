// Idiomatic "goroutines are cheap": one goroutine per item.
package main

import (
	"fmt"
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
	var wg sync.WaitGroup
	wg.Add(n)
	for i := 0; i < n; i++ {
		go func(i int) {
			out[i] = collatz(int64(i + 1))
			wg.Done()
		}(i)
	}
	wg.Wait()
	var total int64
	for _, v := range out {
		total += v
	}
	fmt.Println(total)
}
