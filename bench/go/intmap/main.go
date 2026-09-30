// An int-keyed map under churn: insert 2M keys, look them all up, update, remove half, sum.
package main

import "fmt"

func main() {
	m := map[int64]int64{}
	x := int64(7)
	keys := []int64{}
	for i := int64(0); i < 2_000_000; i++ {
		x = x*6364136223846793005 + 1442695040888963407
		k := (x >> 20) & 0xffffffffff
		keys = append(keys, k)
		m[k] = i
	}
	hits := int64(0)
	for r := 0; r < 3; r++ {
		for _, k := range keys {
			if _, ok := m[k]; ok {
				hits++
				m[k]++
			}
		}
	}
	for i, k := range keys {
		if i%2 == 0 {
			delete(m, k)
		}
	}
	s := int64(0)
	for _, v := range m {
		s += v % 1000
	}
	fmt.Println(len(m), hits, s)
}
