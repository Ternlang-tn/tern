// Text in and out: format 2M CSV lines, then split and parse them back.
package main

import (
	"fmt"
	"strconv"
	"strings"
)

func main() {
	var b strings.Builder
	for i := int64(0); i < 2_000_000; i++ {
		fmt.Fprintf(&b, "%d,%d,user%d,%t\n", i, i*7%1000003, i%1000, i%3 == 0)
	}
	out := b.String()
	var total, names, trues int64
	for _, line := range strings.Split(out, "\n") {
		if line == "" {
			continue
		}
		f := strings.Split(line, ",")
		a, _ := strconv.ParseInt(f[0], 10, 64)
		c, _ := strconv.ParseInt(f[1], 10, 64)
		total += a + c
		if strings.HasSuffix(f[2], "7") {
			names++
		}
		if f[3] == "true" {
			trues++
		}
	}
	fmt.Println(len(out), total, names, trues)
}
