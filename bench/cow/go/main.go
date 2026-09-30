// Copy-on-write benchmark, Go side: Go has no value semantics for slices or maps, so each
// snapshot is an explicit copy (slices.Clone, a row-by-row deep copy, maps.Clone).
package main

import (
	"fmt"
	"maps"
	"os"
	"slices"
)

func next(x uint64) uint64 { return x*6364136223846793005 + 1442695040888963407 }
func pick(x uint64, n int) int { return int((x >> 33) % uint64(n)) }

func flat() int64 {
	n := 200000
	state := make([]int64, n)
	ring := make([][]int64, 8)
	x := uint64(1)
	for step := 0; step < 2000; step++ {
		for k := 0; k < 16; k++ {
			x = next(x)
			state[pick(x, n)] += int64(step + k)
		}
		ring[step%8] = slices.Clone(state)
	}
	var total int64
	for _, s := range ring {
		for i := 0; i < n; i++ {
			total += s[i] * int64(i%7+1)
		}
	}
	return total
}

func rows() int64 {
	n := 1000
	grid := make([][]int64, n)
	for r := range grid {
		grid[r] = make([]int64, n)
	}
	ring := make([][][]int64, 8)
	x := uint64(1)
	for step := 0; step < 2000; step++ {
		x = next(x)
		grid[pick(x, n)][int((x>>13)%uint64(n))] += int64(step)
		snap := make([][]int64, n)
		for r := range grid {
			snap[r] = slices.Clone(grid[r])
		}
		ring[step%8] = snap
	}
	var total int64
	for _, g := range ring {
		for r := 0; r < n; r++ {
			for c := 0; c < n; c++ {
				total += g[r][c] * int64((r+c)%7+1)
			}
		}
	}
	return total
}

func mapsBench() int64 {
	n := 100000
	state := make(map[int64]int64, n)
	keys := make([]int64, 0, n)
	for i := 0; i < n; i++ {
		k := int64(i * 7919 % 1000003)
		state[k] = int64(i)
		keys = append(keys, k)
	}
	ring := make([]map[int64]int64, 4)
	x := uint64(1)
	for step := 0; step < 300; step++ {
		for k := 0; k < 16; k++ {
			x = next(x)
			state[keys[pick(x, n)]] += int64(step + k)
		}
		ring[step%4] = maps.Clone(state)
	}
	var total int64
	for _, m := range ring {
		for k, v := range m {
			total += v * (k%7 + 1)
		}
	}
	return total
}

func main() {
	which := "flat"
	if len(os.Args) > 1 {
		which = os.Args[1]
	}
	switch which {
	case "flat":
		fmt.Println(flat())
	case "rows":
		fmt.Println(rows())
	case "map":
		fmt.Println(mapsBench())
	}
}
