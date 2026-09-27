package main

import (
	"fmt"
	"sync"
)

func fibSeq(n int64) int64 {
	if n < 2 {
		return n
	}
	return fibSeq(n-1) + fibSeq(n-2)
}

func pfib(n int64) int64 {
	if n < 20 {
		return fibSeq(n)
	}
	var a int64
	var wg sync.WaitGroup
	wg.Add(1)
	go func() { a = pfib(n - 1); wg.Done() }()
	b := pfib(n - 2)
	wg.Wait()
	return a + b
}

func main() { fmt.Println(pfib(44)) }
