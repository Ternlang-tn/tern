//go:build ignore

// Redis client benchmark with rueidis (auto-pipelining, like Tern's and redis-rs's
// multiplexed connections), GOMAXPROCS=1, 256 goroutines.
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

	"github.com/redis/rueidis"
)

func main() {
	ctx := context.Background()
	addr := strings.TrimPrefix(os.Args[1], "redis://")
	c, err := rueidis.NewClient(rueidis.ClientOption{InitAddress: []string{addr}, DisableCache: true})
	if err != nil {
		panic(err)
	}
	run := func(kind, per int) int {
		t0 := time.Now()
		var wg sync.WaitGroup
		for i := 0; i < 256; i++ {
			wg.Add(1)
			go func() {
				for j := 0; j < per; j++ {
					if kind == 0 {
						k := "bench:" + strconv.Itoa(rand.Intn(10000)+1)
						c.Do(ctx, c.B().Set().Key(k).Value("value").Build())
						c.Do(ctx, c.B().Get().Key(k).Build())
					} else {
						cmds := make(rueidis.Commands, 0, 10)
						for n := 0; n < 10; n++ {
							cmds = append(cmds, c.B().Incr().Key("bench:p").Build())
						}
						c.DoMulti(ctx, cmds...)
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
