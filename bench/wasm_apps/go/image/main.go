package main

import "fmt"

func main() {
	w, h := 1024, 1024
	px := make([]byte, w*h*4)
	for i := range px {
		px[i] = byte((uint64(i) * 2654435761 >> 24) & 255)
	}
	gray := make([]byte, w*h)
	out := make([]byte, w*h)
	var check int64
	for round := 0; round < 10; round++ {
		for i := 0; i < w*h; i++ {
			gray[i] = byte((uint32(px[i*4])*77 + uint32(px[i*4+1])*150 + uint32(px[i*4+2])*29) >> 8)
		}
		for y := 1; y < h-1; y++ {
			for x := 1; x < w-1; x++ {
				var s uint32
				for dy := -1; dy <= 1; dy++ {
					r := (y+dy)*w + x
					s += uint32(gray[r-1]) + uint32(gray[r]) + uint32(gray[r+1])
				}
				out[y*w+x] = byte(s / 9)
			}
		}
		for i := 0; i < w*h; i++ {
			check += int64(out[i])
		}
		px[round]++
	}
	fmt.Println(check)
}
