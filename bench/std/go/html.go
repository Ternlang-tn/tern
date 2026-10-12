//go:build ignore

// HTML templates: the same work as bench/std/tern/html.tn, with html/template.
package main

import (
	"fmt"
	"html/template"
	"strings"
	"time"
)

type User struct {
	ID    int
	Name  string
	Email string
	Admin bool
	Score float64
	Tags  []string
}

type Page struct {
	Title string
	Users []User
}

const page = `<!doctype html>
<html><head><title>{{.Title}}</title></head>
<body>
<h1>{{.Title}}</h1>
<table>
{{range $i, $u := .Users}}<tr class="{{if $u.Admin}}admin{{else}}user{{end}}">
  <td>{{$i}}</td><td>{{$u.ID}}</td><td>{{$u.Name}}</td><td><a href="/u/{{$u.ID}}">{{$u.Email}}</a></td>
  <td>{{$u.Score}}</td><td>{{range $u.Tags}}<span>{{.}}</span>{{end}}</td>
</tr>
{{end}}</table>
</body></html>
`

type Hello struct {
	Name string
	N    int
}

var x int64

func next() int64 {
	x = x*6364136223846793005 + 1442695040888963407
	return int64(uint64(x)>>33) & 0x7fffffff
}

func makePage(n int) Page {
	x = 7
	names := []string{"Ada", "Bob <b>", "Chloé", "D'Arcy", "Eve & Mallory", "Frank \"Fr\"", "Grace", "Heinrich Müller"}
	langs := []string{"go", "rust", "c++", "<tern>", "web"}
	var users []User
	for i := 0; i < n; i++ {
		var tags []string
		for k := int64(0); k < next()%4; k++ {
			tags = append(tags, langs[next()%5])
		}
		name := names[next()%8]
		admin := next()%5 == 0
		users = append(users, User{i + 1000, name, strings.ReplaceAll(strings.ToLower(name), " ", ".") + "@example.com", admin, float64(next()%10000) / 100.0, tags})
	}
	return Page{"Users & friends", users}
}

func text() string {
	parts := []string{"plain words here ", "a < b ", "Tom & Jerry ", "\"quoted\" ", "it's ", "long run of ordinary text without anything special in it at all ", "é ü "}
	x = 3
	var b strings.Builder
	for b.Len() < 1<<20 {
		b.WriteString(parts[next()%7])
	}
	return b.String()
}

func main() {
	p := makePage(1000)
	t1 := template.Must(template.New("page").Parse(page))
	runs := 300
	sum := 0
	t := time.Now()
	for r := 0; r < runs; r++ {
		var b strings.Builder
		t1.Execute(&b, p)
		sum += b.Len()
	}
	fmt.Printf("page_us %d %d\n", time.Since(t).Microseconds()/int64(runs), sum)
	t2 := template.Must(template.New("small").Parse("<p>Hello {{.Name}}, you have {{.N}} messages</p>"))
	n := 1000000
	sum = 0
	t = time.Now()
	for i := 0; i < n; i++ {
		var b strings.Builder
		t2.Execute(&b, Hello{"Ada <3", i % 10})
		sum += b.Len()
	}
	fmt.Printf("small_ns %d %d\n", time.Since(t).Nanoseconds()/int64(n), sum)
	s := text()
	sum = 0
	t = time.Now()
	for r := 0; r < 300; r++ {
		sum += len(template.HTMLEscapeString(s))
	}
	fmt.Printf("escape_MBps %d %d\n", int(float64(len(s)*300)/time.Since(t).Seconds()/1e6), sum)
}
