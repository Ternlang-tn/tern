// 100k goroutines all waiting at once (each sleeps 1s): the memory a waiting goroutine costs
package main

import (
	"fmt"
	"sync"
	"sync/atomic"
	"time"
)

func main() {
	var total int64
	var wg sync.WaitGroup
	for i := 0; i < 100000; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			time.Sleep(1000 * time.Millisecond)
			atomic.AddInt64(&total, 1)
		}()
	}
	wg.Wait()
	fmt.Println(total)
}
