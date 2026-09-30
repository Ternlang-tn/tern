package main

import (
	"encoding/json"
	"fmt"
)

type User struct {
	ID     int64    `json:"id"`
	Name   string   `json:"name"`
	Email  string   `json:"email"`
	Tags   []string `json:"tags"`
	Active bool     `json:"active"`
}

func main() {
	users := make([]User, 0, 100000)
	for i := int64(0); i < 100000; i++ {
		users = append(users, User{i, fmt.Sprintf("user%d", i), fmt.Sprintf("user%d@example.com", i),
			[]string{fmt.Sprintf("t%d", i%10), fmt.Sprintf("g%d", i%7)}, i%3 == 0})
	}
	var check int64
	for r := 0; r < 5; r++ {
		text, _ := json.Marshal(users)
		var back []User
		if err := json.Unmarshal(text, &back); err != nil {
			panic(err)
		}
		check += int64(len(text))
		for _, u := range back {
			check += u.ID + int64(len(u.Name)) + int64(len(u.Tags))
			if u.Active {
				check++
			}
		}
	}
	fmt.Println(check)
}
