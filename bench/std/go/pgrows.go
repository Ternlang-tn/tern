//go:build ignore

// PostgreSQL rows into structs with pgx (pgxpool, 16 connections), GOMAXPROCS=1, 256
// goroutines: each request reads a page of 100 `people` rows, nullable columns as pointers
// (what sqlc generates with emit_pointers_for_null_types). Same work as tern/pgrows.tn.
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

type Person struct {
	ID     int64
	Name   string
	Email  *string
	Score  *float64
	Active bool
}

func main() {
	ctx := context.Background()
	cfg, _ := pgxpool.ParseConfig(os.Args[1])
	cfg.MaxConns = 16
	db, err := pgxpool.NewWithConfig(ctx, cfg)
	if err != nil {
		panic(err)
	}
	page := func(after int64) []Person {
		rows, err := db.Query(ctx, "SELECT id, name, email, score, active FROM people WHERE id > $1 ORDER BY id LIMIT $2", after, 100)
		if err != nil {
			panic(err)
		}
		defer rows.Close()
		var out []Person
		for rows.Next() {
			var p Person
			if err := rows.Scan(&p.ID, &p.Name, &p.Email, &p.Score, &p.Active); err != nil {
				panic(err)
			}
			out = append(out, p)
		}
		if err := rows.Err(); err != nil {
			panic(err)
		}
		return out
	}
	one := func() int {
		t := 0
		for _, p := range page(int64(rand.Intn(9901))) {
			t += len(p.Name)
			if p.Email != nil {
				t += len(*p.Email)
			}
			if p.Score != nil {
				t += int(*p.Score)
			}
			if p.Active {
				t++
			}
		}
		return t
	}
	run := func(per int) int {
		t0 := time.Now()
		var wg sync.WaitGroup
		for i := 0; i < 256; i++ {
			wg.Add(1)
			go func() {
				for j := 0; j < per; j++ {
					one()
				}
				wg.Done()
			}()
		}
		wg.Wait()
		return int(float64(256*per) / time.Since(t0).Seconds())
	}
	run(4)
	fmt.Printf("rows100_rps %d\n", run(40))
}
