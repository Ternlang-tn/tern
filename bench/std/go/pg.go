//go:build ignore

// PostgreSQL client benchmark with pgx (pgxpool, 16 connections), GOMAXPROCS=1, 256 goroutines.
package main

import (
	"context"
	"fmt"
	"math/rand"
	"os"
	"sync"
	"time"

	"github.com/jackc/pgx/v5/pgxpool"
)

type World struct{ ID, RandomNumber int32 }

func main() {
	ctx := context.Background()
	cfg, _ := pgxpool.ParseConfig(os.Args[1])
	cfg.MaxConns = 16
	db, err := pgxpool.NewWithConfig(ctx, cfg)
	if err != nil {
		panic(err)
	}
	fetch := func(id int) World {
		var w World
		if err := db.QueryRow(ctx, "SELECT id, randomnumber FROM world WHERE id = $1", id).Scan(&w.ID, &w.RandomNumber); err != nil {
			panic(err)
		}
		return w
	}
	one := func(kind int) int {
		if kind == 0 {
			return int(fetch(rand.Intn(10000) + 1).RandomNumber)
		}
		t := 0
		for i := 0; i < 20; i++ {
			w := fetch(rand.Intn(10000) + 1)
			if kind == 2 {
				if _, err := db.Exec(ctx, "UPDATE world SET randomnumber = $1 WHERE id = $2", rand.Intn(10000)+1, w.ID); err != nil {
					panic(err)
				}
			}
			t += int(w.RandomNumber)
		}
		return t
	}
	run := func(kind, per int) int {
		t0 := time.Now()
		var wg sync.WaitGroup
		for i := 0; i < 256; i++ {
			wg.Add(1)
			go func() {
				for j := 0; j < per; j++ {
					one(kind)
				}
				wg.Done()
			}()
		}
		wg.Wait()
		return int(float64(256*per) / time.Since(t0).Seconds())
	}
	run(0, 20)
	fmt.Printf("single_rps %d\n", run(0, 200))
	fmt.Printf("queries20_rps %d\n", run(1, 20))
	fmt.Printf("updates20_rps %d\n", run(2, 5))
}
