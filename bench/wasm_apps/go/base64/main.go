package main

import (
	"encoding/base64"
	"fmt"
)

func main() {
	data := make([]byte, 3000000)
	for i := range data {
		data[i] = byte(uint64(i) * 2654435761 >> 24)
	}
	var check int64
	for round := 0; round < 20; round++ {
		enc := base64.StdEncoding.EncodeToString(data)
		dec, err := base64.StdEncoding.DecodeString(enc)
		if err != nil {
			panic(err)
		}
		check += int64(len(enc)) + int64(len(dec)) + int64(dec[round*1000])
	}
	fmt.Println(check)
}
