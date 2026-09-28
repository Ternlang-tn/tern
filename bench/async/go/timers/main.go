// 100k goroutines each sleep 10ms, then finish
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
			time.Sleep(10 * time.Millisecond)
			atomic.AddInt64(&total, 1)
		}()
	}
	wg.Wait()
	fmt.Println(total)
}
