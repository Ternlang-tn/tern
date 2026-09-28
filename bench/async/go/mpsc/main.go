// 8 producers send 1M messages each into one channel; one consumer sums them
package main

import (
	"fmt"
	"sync"
)

func main() {
	ch := make(chan int64, 1024)
	var wg sync.WaitGroup
	for p := 0; p < 8; p++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := int64(0); i < 1000000; i++ {
				ch <- i
			}
		}()
	}
	go func() { wg.Wait(); close(ch) }()
	var total int64
	for x := range ch {
		total += x
	}
	fmt.Println(total)
}
