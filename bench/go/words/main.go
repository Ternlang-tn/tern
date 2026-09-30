// Word frequency: build ~5M words of text, split it, count the words in a map, report the top 10.
package main

import (
	"fmt"
	"sort"
	"strings"
)

func next(x *int64) int64 {
	*x = *x*6364136223846793005 + 1442695040888963407
	return (*x >> 33) & 0x7fffffff
}

func main() {
	x := int64(12345)
	vocab := []string{}
	for i := 0; i < 20000; i++ {
		k := 3 + next(&x)%8
		var b strings.Builder
		for j := int64(0); j < k; j++ {
			b.WriteByte(byte(97 + next(&x)%26))
		}
		vocab = append(vocab, b.String())
	}
	var tb strings.Builder
	for i := 0; i < 5_000_000; i++ {
		r := next(&x) % 20000
		r = r * (next(&x) % 20000) / 20000
		tb.WriteString(vocab[r])
		tb.WriteByte(' ')
	}
	text := tb.String()
	counts := map[string]int{}
	for _, w := range strings.Split(text, " ") {
		if w != "" {
			counts[w]++
		}
	}
	type wc struct {
		w string
		n int
	}
	all := make([]wc, 0, len(counts))
	for w, n := range counts {
		all = append(all, wc{w, n})
	}
	sort.Slice(all, func(i, j int) bool {
		if all[i].n != all[j].n {
			return all[i].n > all[j].n
		}
		return all[i].w < all[j].w
	})
	for _, c := range all[:10] {
		fmt.Println(c.w, c.n)
	}
	fmt.Println(len(counts), len(text))
}
