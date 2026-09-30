// Records: sort 1M by a float key and by a string key (stable), then filter + map.
package main

import (
	"fmt"
	"sort"
)

type Rec struct {
	Name  string
	Age   int64
	Score float64
}

func main() {
	x := int64(99)
	recs := make([]Rec, 0)
	for i := 0; i < 1_000_000; i++ {
		x = x*6364136223846793005 + 1442695040888963407
		a := ((x >> 33) & 0x7fffffff) % 90
		x = x*6364136223846793005 + 1442695040888963407
		s := float64((x>>33)&0x7fffffff) / 2147483648.0
		recs = append(recs, Rec{fmt.Sprintf("user%d", (x>>20)&0xfffff), a, s})
	}
	byScore := append([]Rec(nil), recs...)
	sort.SliceStable(byScore, func(i, j int) bool { return byScore[i].Score < byScore[j].Score })
	byName := append([]Rec(nil), recs...)
	sort.SliceStable(byName, func(i, j int) bool { return byName[i].Name < byName[j].Name })
	adults := []int64{}
	for _, r := range recs {
		if r.Age >= 18 {
			adults = append(adults, r.Age)
		}
	}
	t := int64(0)
	for _, a := range adults {
		t += a
	}
	fmt.Println(byScore[0].Name, byScore[999_999].Name, byName[0].Name, byName[999_999].Name, len(adults), t)
}
