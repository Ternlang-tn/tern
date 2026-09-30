package main

import (
	"fmt"
	"strconv"
	"strings"
)

type Attr struct{ Key, Value string }
type Node struct {
	Tag   string
	Attrs []Attr
	Text  string
	Kids  []Node
}

func item(i, gen int64) Node {
	label := fmt.Sprintf("item %d", i)
	if i%10 == gen%10 {
		label = fmt.Sprintf("item %d (updated %d)", i, gen)
	}
	return Node{"li", []Attr{{"class", "row"}, {"data-id", strconv.FormatInt(i, 10)}}, "", []Node{
		{"span", nil, label, nil}, {"button", []Attr{{"onclick", "remove"}}, "x", nil}}}
}

func page(gen int64) Node {
	items := make([]Node, 0, 2000)
	for i := int64(0); i < 2000; i++ {
		items = append(items, item(i, gen))
	}
	return Node{"div", []Attr{{"id", "app"}}, "", []Node{{"h1", nil, "Todo", nil}, {"ul", nil, "", items}}}
}

func render(n *Node, out *strings.Builder) {
	out.WriteByte('<')
	out.WriteString(n.Tag)
	for _, a := range n.Attrs {
		out.WriteString(" " + a.Key + "=\"" + a.Value + "\"")
	}
	out.WriteByte('>')
	out.WriteString(n.Text)
	for i := range n.Kids {
		render(&n.Kids[i], out)
	}
	out.WriteString("</" + n.Tag + ">")
}

func diff(a, b *Node) int64 {
	if a.Tag != b.Tag || a.Text != b.Text || len(a.Attrs) != len(b.Attrs) || len(a.Kids) != len(b.Kids) {
		return 1
	}
	var c int64
	for i := range a.Kids {
		c += diff(&a.Kids[i], &b.Kids[i])
	}
	return c
}

func main() {
	var check int64
	prev := page(0)
	for gen := int64(1); gen < 51; gen++ {
		cur := page(gen)
		var sb strings.Builder
		render(&cur, &sb)
		check += int64(sb.Len()) + diff(&prev, &cur)
		prev = cur
	}
	fmt.Println(check)
}
