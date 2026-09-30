// file I/O throughput: the same work as bench/std/tern/fileio.tn
package main

import (
	"bufio"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"time"
)

func mbps(bytes int, dt time.Duration) int { return int(float64(bytes) / dt.Seconds() / 1e6) }

func readPieces(path string, n int) int {
	f, _ := os.Open(path)
	r := bufio.NewReader(f)
	buf := make([]byte, n)
	total := 0
	for {
		k, err := r.Read(buf)
		total += k
		if err == io.EOF || k == 0 {
			break
		}
	}
	f.Close()
	return total
}

func main() {
	dir, _ := os.MkdirTemp("", "fileio")
	path := filepath.Join(dir, "data.txt")
	s := time.Now()
	f, _ := os.Create(path)
	w := bufio.NewWriter(f)
	written := 0
	for i := 0; i < 2000000; i++ {
		line := fmt.Sprintf("line %d the quick brown fox %d\n", i, i*7%1000)
		w.WriteString(line)
		written += len(line)
	}
	w.Flush()
	f.Close()
	fmt.Printf("put_MBps %d %d\n", mbps(written, time.Since(s)), written)
	s = time.Now()
	g, _ := os.Open(path)
	r := bufio.NewReader(g)
	total := 0
	for {
		line, err := r.ReadString('\n')
		total += len(line)
		if err != nil {
			break
		}
	}
	g.Close()
	fmt.Printf("read_line_MBps %d %d\n", mbps(total, time.Since(s)), total)
	s = time.Now()
	total = readPieces(path, 65536)
	fmt.Printf("read_64k_MBps %d %d\n", mbps(total, time.Since(s)), total)
	s = time.Now()
	total = readPieces(path, 100)
	fmt.Printf("read_100_MBps %d %d\n", mbps(total, time.Since(s)), total)
	os.RemoveAll(dir)
}
