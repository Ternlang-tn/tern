// two goroutines bounce a counter 1M times over two channels
package main

import "fmt"

func main() {
	a := make(chan int64, 1)
	b := make(chan int64, 1)
	go func() {
		for x := range a {
			b <- x + 1
		}
		close(b)
	}()
	var x int64
	for i := 0; i < 1000000; i++ {
		a <- x
		x = <-b
	}
	close(a)
	fmt.Println(x)
}
