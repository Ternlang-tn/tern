//go:build ignore

// heap, priority queue, deque and bitset: the same work as bench/std/tern/collections.tn, with
// container/heap, gammazero/deque (Go's standard library has no deque), and
// bits-and-blooms/bitset.
package main

import (
	"container/heap"
	"fmt"
	"time"

	"github.com/bits-and-blooms/bitset"
	"github.com/gammazero/deque"
)

type IntHeap []int64

func (h IntHeap) Len() int           { return len(h) }
func (h IntHeap) Less(i, j int) bool { return h[i] < h[j] }
func (h IntHeap) Swap(i, j int)      { h[i], h[j] = h[j], h[i] }
func (h *IntHeap) Push(x any)        { *h = append(*h, x.(int64)) }
func (h *IntHeap) Pop() any {
	old := *h
	n := len(old)
	x := old[n-1]
	*h = old[:n-1]
	return x
}

type item struct{ d, v int64 }
type PQ []item

func (h PQ) Len() int           { return len(h) }
func (h PQ) Less(i, j int) bool { return h[i].d < h[j].d }
func (h PQ) Swap(i, j int)      { h[i], h[j] = h[j], h[i] }
func (h *PQ) Push(x any)        { *h = append(*h, x.(item)) }
func (h *PQ) Pop() any {
	old := *h
	n := len(old)
	x := old[n-1]
	*h = old[:n-1]
	return x
}

func ms(d time.Duration) int64 { return d.Microseconds() / 100 }

func main() {
	t := time.Now()
	h := &IntHeap{}
	var x int64 = 1
	for i := 0; i < 2000000; i++ {
		x = x*6364136223846793005 + 1442695040888963407
		heap.Push(h, int64(uint64(x)>>33)&0xffffff)
	}
	var sum, prev int64 = 0, -1
	ordered := true
	for h.Len() > 0 {
		v := heap.Pop(h).(int64)
		if v < prev {
			ordered = false
		}
		prev = v
		sum += v
	}
	fmt.Println("heap_ms", ms(time.Since(t)), sum)
	n := int64(1000)
	wt := make([]int64, n*n)
	for i := range wt {
		x = x*6364136223846793005 + 1442695040888963407
		wt[i] = 1 + (int64(uint64(x)>>33)&0x7fffffff)%9
	}
	t = time.Now()
	dist := make([]int64, n*n)
	for i := range dist {
		dist[i] = 1 << 62
	}
	q := &PQ{}
	dist[0] = 0
	heap.Push(q, item{0, 0})
	for q.Len() > 0 {
		it := heap.Pop(q).(item)
		d, u := it.d, it.v
		if d > dist[u] {
			continue
		}
		r, c := u/n, u%n
		for k := 0; k < 4; k++ {
			v := int64(-1)
			if k == 0 && r > 0 {
				v = u - n
			} else if k == 1 && r < n-1 {
				v = u + n
			} else if k == 2 && c > 0 {
				v = u - 1
			} else if k == 3 && c < n-1 {
				v = u + 1
			}
			if v >= 0 && d+wt[v] < dist[v] {
				dist[v] = d + wt[v]
				heap.Push(q, item{dist[v], v})
			}
		}
	}
	fmt.Println("dijkstra_ms", ms(time.Since(t)), dist[n*n-1])
	t = time.Now()
	var dq deque.Deque[int64]
	var acc int64
	for i := int64(0); i < 20000000; i++ {
		dq.PushBack(i)
		if i%16 == 0 {
			dq.PushFront(i)
		}
		if dq.Len() > 1000 {
			acc += dq.PopFront()
		}
	}
	fmt.Println("deque_ms", ms(time.Since(t)), acc+int64(dq.Len()))
	t = time.Now()
	lim := uint(100000000)
	comp := bitset.New(lim + 1)
	for i := uint(2); i*i <= lim; i++ {
		if !comp.Test(i) {
			for j := i * i; j <= lim; j += i {
				comp.Set(j)
			}
		}
	}
	primes := int64(lim+1) - int64(comp.Count()) - 2
	var psum int64
	for p := uint(2); p <= lim; p++ {
		if !comp.Test(p) {
			psum += int64(p)
		}
	}
	fmt.Println("sieve_ms", ms(time.Since(t)), primes, psum, ordered)
}
