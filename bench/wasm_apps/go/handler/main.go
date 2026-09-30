package main

import (
	"encoding/json"
	"fmt"
	"strconv"
	"strings"
)

type Order struct {
	Item string `json:"item"`
	Qty  int64  `json:"qty"`
	Note string `json:"note"`
}
type Reply struct {
	Ok    bool     `json:"ok"`
	Route string   `json:"route"`
	Total int64    `json:"total"`
	Items []string `json:"items"`
}

func main() {
	req := "POST /api/orders/42 HTTP/1.1\r\nHost: shop.example\r\nContent-Type: application/json\r\nX-Request-Id: abc123\r\n\r\n{\"item\":\"widget\",\"qty\":3,\"note\":\"gift wrap\"}"
	hb := strings.SplitN(req, "\r\n\r\n", 2)
	lines := strings.Split(hb[0], "\r\n")
	first := strings.Split(lines[0], " ")
	headers := map[string]string{}
	for _, l := range lines[1:] {
		kv := strings.SplitN(l, ": ", 2)
		headers[strings.ToLower(kv[0])] = kv[1]
	}
	path := strings.Split(first[1], "/")
	route := "not_found"
	if first[0] == "POST" && len(path) == 4 && path[2] == "orders" {
		route = "create_order"
	}
	var o Order
	if err := json.Unmarshal([]byte(hb[1]), &o); err != nil {
		route = "bad_request"
	}
	id, _ := strconv.ParseInt(path[3], 10, 64)
	r := Reply{true, route, o.Qty*1250 + id, []string{o.Item, headers["x-request-id"]}}
	b, _ := json.Marshal(r)
	fmt.Println(string(b))
}
