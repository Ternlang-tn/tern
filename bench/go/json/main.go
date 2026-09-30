// JSON: encode 300k structs and decode them back, 3 times (encoding/json).
package main

import (
	"encoding/json"
	"fmt"
)

type Item struct {
	ID     int64    `json:"id"`
	Name   string   `json:"name"`
	Price  float64  `json:"price"`
	Tags   []string `json:"tags"`
	Active bool     `json:"active"`
}

func main() {
	items := make([]Item, 0)
	for i := int64(0); i < 300_000; i++ {
		items = append(items, Item{i, fmt.Sprintf("item number %d", i), float64(i%1000) * 0.25, []string{"a", fmt.Sprintf("t%d", i%7)}, i%2 == 0})
	}
	total := 0
	for r := 0; r < 3; r++ {
		text, _ := json.Marshal(items)
		var back []Item
		if err := json.Unmarshal(text, &back); err != nil {
			fmt.Println("bad")
		}
		total += len(back) + int(back[len(back)-1].ID) + len(back[len(back)-1].Name)
	}
	fmt.Println(total)
}
