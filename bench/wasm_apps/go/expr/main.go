package main

import (
	"fmt"
	"strconv"
)

type Expr struct {
	Op   byte
	V    int64
	A, B *Expr
}

func gen(d int, x *uint64) string {
	*x = *x*6364136223846793005 + 1442695040888963407
	if d == 0 {
		return strconv.FormatUint((*x>>33)%100, 10)
	}
	op := []string{"+", "-", "*"}[(*x>>40)%3]
	a := gen(d-1, x)
	b := gen(d-1, x)
	return "(" + a + op + b + ")"
}

func parse(s string, i *int) *Expr {
	if s[*i] == '(' {
		*i++
		a := parse(s, i)
		op := s[*i]
		*i++
		b := parse(s, i)
		*i++
		return &Expr{Op: op, A: a, B: b}
	}
	var n int64
	for *i < len(s) && s[*i] >= '0' && s[*i] <= '9' {
		n = n*10 + int64(s[*i]-'0')
		*i++
	}
	return &Expr{V: n}
}

func eval(e *Expr) int64 {
	if e.A == nil {
		return e.V
	}
	x, y := eval(e.A), eval(e.B)
	switch e.Op {
	case '+':
		return x + y
	case '-':
		return x - y
	}
	return x * y
}

func main() {
	x := uint64(1)
	texts := make([]string, 200)
	for i := range texts {
		texts[i] = gen(10, &x)
	}
	var check int64
	for round := 0; round < 5; round++ {
		for _, t := range texts {
			i := 0
			check += eval(parse(t, &i))
		}
	}
	fmt.Println(check)
}
