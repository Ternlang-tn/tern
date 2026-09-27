// Same shape as the Tern and Rust versions: one allocation per internal node.
package main

import (
	"fmt"
	"sync"
)

type Tree struct{ kids *[2]Tree }

func make_(depth int) Tree {
	if depth == 0 {
		return Tree{}
	}
	return Tree{&[2]Tree{make_(depth - 1), make_(depth - 1)}}
}

func (t Tree) check() int {
	if t.kids == nil {
		return 1
	}
	return 1 + t.kids[0].check() + t.kids[1].check()
}

func main() {
	n := 21
	fmt.Println("stretch tree of depth", n+1, "check:", make_(n+1).check())
	longLived := make_(n)
	count := (n-4)/2 + 1
	results := make([]int, count)
	var wg sync.WaitGroup
	for k := 0; k < count; k++ {
		wg.Add(1)
		go func(k int) {
			depth := 4 + 2*k
			total := 0
			for i := 0; i < 1<<(n-depth+4); i++ {
				total += make_(depth).check()
			}
			results[k] = total
			wg.Done()
		}(k)
	}
	wg.Wait()
	for k := 0; k < count; k++ {
		depth := 4 + 2*k
		fmt.Println(1<<(n-depth+4), "trees of depth", depth, "check:", results[k])
	}
	fmt.Println("long lived tree of depth", n, "check:", longLived.check())
}
