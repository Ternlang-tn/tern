package main

// The on-disk log of one queue: the same files and formats as ternq (see
// examples/queue/broker/log.tn): segments of "<seq> <at> <len> <crc>\n<body>" records,
// acks.log, and groups.ckpt.

import (
	"bytes"
	"fmt"
	"hash/crc32"
	"os"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"syscall"
)

type Log struct {
	dir     string
	seg     *os.File
	segBase int64
	segSize int64
	segs    []int64
	ack     *os.File
	ackSize int64
}

type RGroup struct {
	name    string
	floor   int64
	next    int64
	unacked []int64
}

type Recovered struct {
	base, end int64
	bodies    [][]byte
	ats       []int64
	groups    []RGroup
	segs      []int64
	lastSize  int64
	records   int64
}

func segPath(dir string, base int64) string { return fmt.Sprintf("%s/%020d.log", dir, base) }

func fatal(msg string) {
	fmt.Println("goq: fatal: " + msg)
	os.Exit(1)
}

func fsyncDir(dir string) {
	if d, err := os.Open(dir); err == nil {
		d.Sync()
		d.Close()
	}
}

// fdatasync, or F_FULLFSYNC on macOS when full is set (as ternq does)
func syncFile(f *os.File, full bool) error {
	if full {
		_, _, e := syscall.Syscall(syscall.SYS_FCNTL, f.Fd(), 51 /* F_FULLFSYNC */, 0)
		if e != 0 {
			return e
		}
		return nil
	}
	_, _, e := syscall.Syscall(syscall.SYS_FDATASYNC, f.Fd(), 0, 0)
	if e != 0 {
		return e
	}
	return nil
}

func openAppend(path string) *os.File {
	f, err := os.OpenFile(path, os.O_WRONLY|os.O_CREATE|os.O_APPEND, 0644)
	if err != nil {
		fatal("can't open " + path)
	}
	return f
}

func openLog(dir string, segs []int64, end, lastSize int64) *Log {
	os.MkdirAll(dir, 0755)
	lg := &Log{dir: dir, segs: segs}
	if len(segs) == 0 {
		lg.segs = []int64{end}
		lg.segBase = end
	} else {
		lg.segBase = segs[len(segs)-1]
		lg.segSize = lastSize
	}
	lg.seg = openAppend(segPath(dir, lg.segBase))
	lg.ack = openAppend(dir + "/acks.log")
	fsyncDir(dir)
	return lg
}

func (lg *Log) roll(base int64) {
	lg.seg.Close()
	lg.segBase = base
	lg.segSize = 0
	lg.segs = append(lg.segs, base)
	lg.seg = openAppend(segPath(lg.dir, base))
	fsyncDir(lg.dir)
}

func (lg *Log) dropSegments(low int64) {
	k := 0
	for k+1 < len(lg.segs) && lg.segs[k+1] <= low {
		os.Remove(segPath(lg.dir, lg.segs[k]))
		k++
	}
	if k > 0 {
		lg.segs = append([]int64(nil), lg.segs[k:]...)
	}
}

func (lg *Log) checkpoint(text []byte, full bool) {
	tmp := lg.dir + "/groups.ckpt.tmp"
	f, err := os.Create(tmp)
	if err != nil {
		fatal("can't write " + tmp)
	}
	f.Write(text)
	syncFile(f, full)
	f.Close()
	os.Rename(tmp, lg.dir+"/groups.ckpt")
	lg.ack.Close()
	os.Truncate(lg.dir+"/acks.log", 0)
	lg.ack = openAppend(lg.dir + "/acks.log")
	lg.ackSize = 0
	fsyncDir(lg.dir)
}

func (lg *Log) close() {
	lg.seg.Close()
	lg.ack.Close()
}

func writeAll(f *os.File, b []byte) {
	if len(b) > 0 {
		if _, err := f.Write(b); err != nil {
			fatal("write to the log failed")
		}
	}
}

// the next non-negative integer at *pos (after spaces), or -1
func readInt(s []byte, pos *int) int64 {
	p := *pos
	for p < len(s) && s[p] == ' ' {
		p++
	}
	v, d := int64(0), 0
	for p < len(s) && s[p] >= '0' && s[p] <= '9' {
		v = v*10 + int64(s[p]-'0')
		p++
		d++
	}
	*pos = p
	if d == 0 || d > 18 {
		return -1
	}
	return v
}

func readWord(s []byte, pos *int) []byte {
	p := *pos
	for p < len(s) && s[p] == ' ' {
		p++
	}
	st := p
	for p < len(s) && s[p] != ' ' && s[p] != '\n' && s[p] != '\r' {
		p++
	}
	*pos = p
	return s[st:p]
}

func recoverQueue(dir string) *Recovered {
	r := &Recovered{}
	if _, err := os.Stat(dir); err != nil {
		return r
	}
	var acked []map[int64]bool
	find := func(name string) int {
		for i := range r.groups {
			if r.groups[i].name == name {
				return i
			}
		}
		return -1
	}
	ck, _ := os.ReadFile(dir + "/groups.ckpt")
	for _, line := range bytes.Split(ck, []byte("\n")) {
		if !bytes.HasPrefix(line, []byte("G ")) {
			continue
		}
		pos := 2
		name := string(readWord(line, &pos))
		floor := readInt(line, &pos)
		next := readInt(line, &pos)
		if name == "" || floor < 0 || next < floor {
			continue
		}
		g := RGroup{name: name, floor: floor, next: next}
		for {
			s := readInt(line, &pos)
			if s < 0 {
				break
			}
			g.unacked = append(g.unacked, s)
		}
		r.groups = append(r.groups, g)
		acked = append(acked, map[int64]bool{})
	}
	al, _ := os.ReadFile(dir + "/acks.log")
	for len(al) > 0 {
		nl := bytes.IndexByte(al, '\n')
		if nl < 0 {
			break
		}
		line := al[:nl]
		al = al[nl+1:]
		if len(line) < 2 {
			continue
		}
		pos := 2
		name := string(readWord(line, &pos))
		gi := find(name)
		if line[0] == 'G' && gi < 0 {
			if floor := readInt(line, &pos); floor >= 0 {
				r.groups = append(r.groups, RGroup{name: name, floor: floor, next: floor})
				acked = append(acked, map[int64]bool{})
			}
		} else if line[0] == 'A' && gi >= 0 {
			for {
				s := readInt(line, &pos)
				if s < 0 {
					break
				}
				acked[gi][s] = true
				if s+1 > r.groups[gi].next {
					r.groups[gi].next = s + 1
				}
			}
		}
	}
	low := int64(-1)
	for _, g := range r.groups {
		if low < 0 || g.floor < low {
			low = g.floor
		}
	}
	if low < 0 {
		low = 0
	}
	ents, _ := os.ReadDir(dir)
	var names []string
	for _, e := range ents {
		if strings.HasSuffix(e.Name(), ".log") && e.Name() != "acks.log" {
			names = append(names, e.Name())
		}
	}
	sort.Strings(names)
	expect := int64(-1)
	stop := false
	for si, name := range names {
		base, err := strconv.ParseInt(strings.TrimSuffix(name, ".log"), 10, 64)
		if err != nil {
			continue
		}
		path := filepath.Join(dir, name)
		if si+1 < len(names) && expect < 0 {
			if nb, err := strconv.ParseInt(strings.TrimSuffix(names[si+1], ".log"), 10, 64); err == nil && nb <= low {
				os.Remove(path)
				continue
			}
		}
		if stop {
			os.Remove(path)
			continue
		}
		data, _ := os.ReadFile(path)
		n := len(data)
		pos := 0
		if expect < 0 {
			expect = base
			r.base = base
			if low > base {
				r.base = low
			}
		}
		for pos < n {
			start := pos
			seq := readInt(data, &pos)
			at := readInt(data, &pos)
			ln := readInt(data, &pos)
			crc := readInt(data, &pos)
			bad := seq != expect || at < 0 || ln < 0 || crc < 0 || pos >= n || data[pos] != '\n'
			if !bad {
				pos++
				bad = pos+int(ln) > n
			}
			if !bad {
				body := data[pos : pos+int(ln)]
				bad = int64(crc32.ChecksumIEEE(body)) != crc
				if !bad {
					if seq >= r.base {
						r.bodies = append(r.bodies, body)
						r.ats = append(r.ats, at)
					}
					pos += int(ln)
					expect++
					r.records++
				}
			}
			if bad {
				fmt.Printf("goq: %s: bad record at byte %d; the log ends there\n", path, start)
				os.Truncate(path, int64(start))
				n = start
				stop = true
				break
			}
		}
		r.segs = append(r.segs, base)
		r.lastSize = int64(n)
	}
	if expect < 0 {
		expect = low
		r.base = low
	}
	r.end = expect
	if r.base > r.end {
		r.base = r.end
	}
	for gi := range r.groups {
		g := &r.groups[gi]
		if g.next > r.end {
			g.next = r.end
		}
		ckNext := g.next
		var keep []int64
		for _, s := range g.unacked {
			if s >= r.base && !acked[gi][s] {
				keep = append(keep, s)
			}
		}
		hi := g.next
		for k := range acked[gi] {
			if k+1 > hi {
				hi = k + 1
			}
		}
		if hi > r.end {
			hi = r.end
		}
		s := ckNext
		if r.base > s {
			s = r.base
		}
		for ; s < hi; s++ {
			if !acked[gi][s] {
				keep = append(keep, s)
			}
		}
		g.next = hi
		if len(keep) == 0 {
			g.floor = g.next
		} else {
			g.floor = keep[0]
		}
		g.unacked = keep
	}
	return r
}
