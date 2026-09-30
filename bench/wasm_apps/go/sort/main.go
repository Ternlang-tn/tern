package main

import (
	"fmt"
	"sort"
)

type Rec struct{ ID, Score int64 }

func main() {
	x := uint64(1)
	recs := make([]Rec, 0, 1000000)
	for i := int64(0); i < 1000000; i++ {
		x = x*6364136223846793005 + 1442695040888963407
		recs = append(recs, Rec{i, int64((x >> 33) % 1000000)})
	}
	names := make([]string, 0, 200000)
	for i := 0; i < 200000; i++ {
		x = x*6364136223846793005 + 1442695040888963407
		names = append(names, fmt.Sprintf("n%d", (x>>33)%1000000))
	}
	var check int64
	for round := 0; round < 3; round++ {
		by := append([]Rec(nil), recs...)
		sort.SliceStable(by, func(a, b int) bool { return by[a].Score < by[b].Score })
		check += by[0].ID + by[len(by)-1].ID + by[500000].Score + by[500000].ID
		ns := append([]string(nil), names...)
		sort.Strings(ns)
		check += int64(len(ns[0])) + int64(len(ns[len(ns)-1])) + int64(ns[100000][1])
	}
	fmt.Println(check)
}
