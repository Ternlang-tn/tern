package main

import (
	"fmt"
	"sort"
	"strings"
)

func main() {
	vocab := make([]string, 5000)
	for i := int64(0); i < 5000; i++ {
		vocab[i] = fmt.Sprintf("w%d", i*7919%100003)
	}
	x := uint64(1)
	parts := make([]string, 0, 2000000)
	for i := 0; i < 2000000; i++ {
		x = x*6364136223846793005 + 1442695040888963407
		k := (x >> 33) % 5000
		parts = append(parts, vocab[k*k%5000])
	}
	text := strings.Join(parts, " ")
	counts := map[string]int64{}
	for _, w := range strings.Split(text, " ") {
		counts[w]++
	}
	words := make([]string, 0, len(counts))
	for w := range counts {
		words = append(words, w)
	}
	key := func(w string) int64 { return -counts[w]*1000000 + int64(w[1]) }
	sort.Slice(words, func(a, b int) bool { return key(words[a]) < key(words[b]) })
	check := int64(len(counts))
	for i := 0; i < 10; i++ {
		check = check*31 + counts[words[i]]
	}
	fmt.Println(check)
}
