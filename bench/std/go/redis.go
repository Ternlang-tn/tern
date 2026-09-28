//go:build ignore

// Redis client benchmark with go-redis (pool of 16), GOMAXPROCS=1, 256 goroutines.
package main

import (
	"context"
	"fmt"
	"math/rand"
	"os"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/redis/go-redis/v9"
)

func main() {
	ctx := context.Background()
	addr := strings.TrimPrefix(os.Args[1], "redis://")
	c := redis.NewClient(&redis.Options{Addr: addr, PoolSize: 16})
	run := func(kind, per int) int {
		t0 := time.Now()
		var wg sync.WaitGroup
		for i := 0; i < 256; i++ {
			wg.Add(1)
			go func() {
				for j := 0; j < per; j++ {
					if kind == 0 {
						k := "bench:" + strconv.Itoa(rand.Intn(10000)+1)
						c.Set(ctx, k, "value", 0)
						c.Get(ctx, k)
					} else {
						p := c.Pipeline()
						for n := 0; n < 10; n++ {
							p.Incr(ctx, "bench:p")
						}
						p.Exec(ctx)
					}
				}
				wg.Done()
			}()
		}
		wg.Wait()
		ops := 256 * per * 2
		if kind == 1 {
			ops = 256 * per * 10
		}
		return int(float64(ops) / time.Since(t0).Seconds())
	}
	run(0, 20)
	fmt.Printf("setget_ops %d\n", run(0, 400))
	fmt.Printf("pipeline10_ops %d\n", run(1, 200))
}
