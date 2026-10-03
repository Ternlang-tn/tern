// binary: the same work as bench/std/tern/binary.tn, with encoding/binary (Append* and the
// byte-order getters, Uvarint/Varint on the slice). See that file for the workload.
package main

import (
	"encoding/binary"
	"fmt"
	"math"
	"time"
)

const (
	N    = 100_000
	M    = 500_000
	REPS = 20
)

func mops(n int, dt float64) int { return int(float64(n*REPS) / dt / 1e6) }

func putFixed(a []uint64) []byte {
	var b []byte
	for _, v := range a {
		b = binary.BigEndian.AppendUint16(b, uint16(v))
		b = binary.BigEndian.AppendUint32(b, uint32(v>>16))
		b = binary.LittleEndian.AppendUint64(b, v)
		b = binary.BigEndian.AppendUint64(b, math.Float64bits(float64(int64(v)&0xffff)))
	}
	return b
}

func getFixed(buf []byte) int64 {
	var a, b, c, d int64
	p := 0
	for i := 0; i < N; i++ {
		a += int64(binary.BigEndian.Uint16(buf[p:]))
		b += int64(binary.BigEndian.Uint32(buf[p+2:]))
		c += int64(binary.LittleEndian.Uint64(buf[p+6:]))
		if math.Float64frombits(binary.BigEndian.Uint64(buf[p+14:])) > 32768.0 {
			d++
		}
		p += 22
	}
	return a + b + c + d
}

// a reader: Go's idiom is to check the length, then re-slice as it goes
func readFixed(buf []byte) int64 {
	var a, b, c, d int64
	s := buf
	for i := 0; i < N; i++ {
		if len(s) < 22 {
			panic("short")
		}
		a += int64(binary.BigEndian.Uint16(s))
		b += int64(binary.BigEndian.Uint32(s[2:]))
		c += int64(binary.LittleEndian.Uint64(s[6:]))
		if math.Float64frombits(binary.BigEndian.Uint64(s[14:])) > 32768.0 {
			d++
		}
		s = s[22:]
	}
	return a + b + c + d
}

func getMixed(enc []byte) int64 {
	var s int64
	b := enc
	for i := 0; i < M; i++ {
		v, k := binary.Uvarint(b)
		if k <= 0 {
			panic("bad varint")
		}
		s += int64(v)
		b = b[k:]
	}
	return s
}

func getSmall(enc []byte) int64 {
	var s int64
	b := enc
	for i := 0; i < M; i++ {
		v, k := binary.Varint(b)
		if k <= 0 {
			panic("bad varint")
		}
		s += v
		b = b[k:]
	}
	return s
}

func main() {
	runs := 5
	a := make([]uint64, 0, N)
	x := uint64(7)
	for i := 0; i < N; i++ {
		x = x*6364136223846793005 + 1442695040888963407
		a = append(a, x)
	}
	mixed := make([]uint64, 0, M)
	small := make([]int64, 0, M)
	for i := 0; i < M; i++ {
		x = x*6364136223846793005 + 1442695040888963407
		sh := ((x >> 32) & 0xffffffff) % 64
		if sh < 63 {
			mixed = append(mixed, ((x>>1)&0x7fffffffffffffff|(1<<62))>>(62-sh))
		} else {
			mixed = append(mixed, x|(1<<63))
		}
		small = append(small, int64((x>>40)%8000)-4000)
	}
	best := 1e9
	var buf []byte
	for r := 0; r < runs; r++ {
		t := time.Now()
		for k := 0; k < REPS; k++ {
			buf = putFixed(a)
		}
		best = min(best, time.Since(t).Seconds())
	}
	fmt.Printf("fixed_put_Mops %d %d\n", mops(N, best), len(buf))
	best = 1e9
	var sum int64
	for r := 0; r < runs; r++ {
		t := time.Now()
		for k := 0; k < REPS; k++ {
			sum += getFixed(buf)
		}
		best = min(best, time.Since(t).Seconds())
	}
	fmt.Printf("fixed_get_Mops %d %d\n", mops(N, best), sum)
	best = 1e9
	sum = 0
	for r := 0; r < runs; r++ {
		t := time.Now()
		for k := 0; k < REPS; k++ {
			sum += readFixed(buf)
		}
		best = min(best, time.Since(t).Seconds())
	}
	fmt.Printf("fixed_reader_Mops %d %d\n", mops(N, best), sum)
	for _, kind := range []string{"mixed", "small"} {
		best = 1e9
		var enc []byte
		for r := 0; r < runs; r++ {
			t := time.Now()
			for k := 0; k < REPS; k++ {
				var b []byte
				if kind == "mixed" {
					for _, v := range mixed {
						b = binary.AppendUvarint(b, v)
					}
				} else {
					for _, v := range small {
						b = binary.AppendVarint(b, v)
					}
				}
				enc = b
			}
			best = min(best, time.Since(t).Seconds())
		}
		fmt.Printf("varint_%s_put_Mops %d %d\n", kind, mops(M, best), len(enc))
		best = 1e9
		sum = 0
		for r := 0; r < runs; r++ {
			t := time.Now()
			for k := 0; k < REPS; k++ {
				if kind == "mixed" {
					sum += getMixed(enc)
				} else {
					sum += getSmall(enc)
				}
			}
			best = min(best, time.Since(t).Seconds())
		}
		fmt.Printf("varint_%s_get_Mops %d %d\n", kind, mops(M, best), sum)
	}
}
