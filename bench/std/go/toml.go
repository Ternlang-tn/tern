// TOML: the same work as bench/std/tern/toml.tn, with pelletier/go-toml v2 (the fastest Go
// TOML library).
package main

import (
	"fmt"
	"strconv"
	"strings"
	"time"

	"github.com/pelletier/go-toml/v2"
)

type Package struct {
	Name         string   `toml:"name"`
	Version      string   `toml:"version"`
	Source       string   `toml:"source"`
	Checksum     string   `toml:"checksum"`
	Dependencies []string `toml:"dependencies"`
}

type Lock struct {
	Version int       `toml:"version"`
	Package []Package `toml:"package"`
}

type Tls struct {
	Cert string `toml:"cert"`
	Key  string `toml:"key"`
}
type Server struct {
	Host    string  `toml:"host"`
	Port    int     `toml:"port"`
	Timeout float64 `toml:"timeout"`
	Tls     Tls     `toml:"tls"`
}
type Database struct {
	Url      string   `toml:"url"`
	Pool     int      `toml:"pool"`
	Replicas []string `toml:"replicas"`
}
type Route struct {
	Path    string   `toml:"path"`
	Methods []string `toml:"methods"`
	Limit   int      `toml:"limit"`
}
type Config struct {
	Title    string          `toml:"title"`
	Started  time.Time       `toml:"started"`
	Server   Server          `toml:"server"`
	Database Database        `toml:"database"`
	Route    []Route         `toml:"route"`
	Features map[string]bool `toml:"features"`
}

func lockfile() string {
	words := []string{"serde", "tokio", "core", "util", "derive", "sys", "macros", "impl"}
	hex := "0123456789abcdef"
	var x int64 = 77
	next := func() int64 {
		x = x*6364136223846793005 + 1442695040888963407
		return int64(uint64(x)>>33) & 0x7fffffff
	}
	var s strings.Builder
	s.WriteString("version = 4\n\n")
	for i := int64(0); i < 40000; i++ {
		v := next()
		s.WriteString("[[package]]\nname = \"pkg" + strconv.FormatInt(i, 10) + "-" + words[v%8] + "\"\n")
		s.WriteString("version = \"" + strconv.FormatInt(v%10, 10) + "." + strconv.FormatInt((v/10)%20, 10) + "." + strconv.FormatInt((v/200)%30, 10) + "\"\n")
		s.WriteString("source = \"registry+https://github.com/rust-lang/crates.io-index\"\nchecksum = \"")
		for k := 0; k < 64; k++ {
			s.WriteByte(hex[next()%16])
		}
		s.WriteString("\"\n")
		nd := v % 5
		if nd > 0 {
			s.WriteString("dependencies = [\n")
			for d := int64(0); d < nd; d++ {
				w := next()
				s.WriteString(" \"pkg" + strconv.FormatInt(w%(i+1), 10))
				if w%3 == 0 {
					s.WriteString(" " + strconv.FormatInt(w%7, 10) + ".0.0")
				}
				s.WriteString("\",\n")
			}
			s.WriteString("]\n")
		}
		s.WriteString("\n")
	}
	return s.String()
}

func config() string {
	s := "title = \"service\"\nstarted = 2026-10-03T08:00:00Z\n\n[server]\nhost = \"0.0.0.0\"\nport = 8_080\ntimeout = 30.5\ntls = { cert = \"/etc/tls/cert.pem\", key = \"/etc/tls/key.pem\" }\n\n"
	s += "[database]\nurl = \"postgres://app:secret@db.internal:5432/app?sslmode=require\"\npool = 16\nreplicas = [\"db1.internal:5432\", \"db2.internal:5432\", \"db3.internal:5432\"]\n\n"
	for i := 0; i < 8; i++ {
		s += "[[route]]\npath = \"/api/v1/resource" + strconv.Itoa(i) + "/{id}\"\nmethods = [\"GET\", \"POST\", \"DELETE\"]\nlimit = " + strconv.Itoa(100*(i+1)) + "\n\n"
	}
	s += "[features]\n"
	for i := 0; i < 12; i++ {
		b := "false"
		if i%2 == 0 {
			b = "true"
		}
		s += "flag_" + strconv.Itoa(i) + " = " + b + "\n"
	}
	return s
}

func mbps(bytes int, dt time.Duration) int { return int(float64(bytes) / dt.Seconds() / 1e6) }

func main() {
	text := []byte(lockfile())
	fmt.Println("bytes", len(text))
	runs := 5
	best := time.Hour
	sum := 0
	for r := 0; r < runs; r++ {
		t := time.Now()
		var v map[string]any
		if err := toml.Unmarshal(text, &v); err != nil {
			panic(err)
		}
		if d := time.Since(t); d < best {
			best = d
		}
		sum += len(v["package"].([]any))
	}
	fmt.Println("parse_MBps", mbps(len(text), best), sum)
	best = time.Hour
	sum = 0
	var lock Lock
	for r := 0; r < runs; r++ {
		t := time.Now()
		var l Lock
		if err := toml.Unmarshal(text, &l); err != nil {
			panic(err)
		}
		if d := time.Since(t); d < best {
			best = d
		}
		sum += len(l.Package)
		for _, p := range l.Package {
			sum += len(p.Dependencies)
		}
		lock = l
	}
	fmt.Println("decode_MBps", mbps(len(text), best), sum)
	best = time.Hour
	sum = 0
	for r := 0; r < runs; r++ {
		t := time.Now()
		out, err := toml.Marshal(lock)
		if err != nil {
			panic(err)
		}
		if d := time.Since(t); d < best {
			best = d
		}
		sum += len(out)
	}
	fmt.Println("encode_MBps", mbps(len(text), best), sum)
	c := []byte(config())
	n := 20000
	sum = 0
	t := time.Now()
	for i := 0; i < n; i++ {
		var cfg Config
		if err := toml.Unmarshal(c, &cfg); err != nil {
			panic(err)
		}
		sum += cfg.Server.Port + len(cfg.Route) + len(cfg.Features)
	}
	fmt.Println("config_ns", time.Since(t).Nanoseconds()/int64(n), sum)
}
