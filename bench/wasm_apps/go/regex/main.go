package main

import (
	"fmt"
	"regexp"
	"strings"
)

func main() {
	parts := make([]string, 0, 200000)
	x := uint64(1)
	for i := uint64(0); i < 200000; i++ {
		x = x*6364136223846793005 + 1442695040888963407
		k := (x >> 33) % 100
		if k < 10 {
			parts = append(parts, fmt.Sprintf("user%d@site%d.com", i, i%97))
		} else {
			parts = append(parts, fmt.Sprintf("word%d", k))
		}
	}
	text := strings.Join(parts, " ")
	r := regexp.MustCompile(`[a-z0-9]+@[a-z0-9]+\.com`)
	var check int64
	for round := 0; round < 5; round++ {
		for _, m := range r.FindAllStringIndex(text, -1) {
			check += int64(m[1] - m[0])
		}
		check++
	}
	fmt.Println(check)
}
