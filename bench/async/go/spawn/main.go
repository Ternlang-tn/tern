// spawn 1M goroutines, join them all
package main

import "fmt"

func main() {
	n := 1000000
	chs := make([]chan int64, n)
	for i := 0; i < n; i++ {
		c := make(chan int64, 1)
		chs[i] = c
		go func(i int64) { c <- i % 7 }(int64(i))
	}
	var total int64
	for _, c := range chs {
		total += <-c
	}
	fmt.Println(total)
}
