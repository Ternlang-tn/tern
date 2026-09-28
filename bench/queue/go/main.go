// goq: the ternq broker's design and protocol in Go, for the benchmarks in
// bench/queue. Same wire protocol (examples/queue/broker/server.tn), same log format,
// same group commit and fsync policy. Flags match ternq's.
package main

import (
	"bufio"
	"flag"
	"fmt"
	"hash/crc32"
	"io"
	"net"
	"os"
	"os/signal"
	"sort"
	"strconv"
	"sync"
	"syscall"
	"time"
)

type Config struct {
	dir          string
	host         string
	port         int
	sync         int
	intervalMs   int64
	full         bool
	segmentBytes int64
	visibilityMs int64
	maxAttempts  int
	ckptBytes    int64
}

type Broker struct {
	cfg    *Config
	mu     sync.Mutex
	queues map[string]chan Cmd
}

func (b *Broker) inbox(name string) chan Cmd {
	b.mu.Lock()
	defer b.mu.Unlock()
	if in, ok := b.queues[name]; ok {
		return in
	}
	in := make(chan Cmd, 65536)
	b.queues[name] = in
	go func() { newQueue(name, b.cfg, b, in).run(make(chan int64, 1)) }()
	return in
}

func validName(s []byte) bool {
	if len(s) == 0 || len(s) > 200 || s[0] == '.' {
		return false
	}
	for _, c := range s {
		if !(c >= '0' && c <= '9' || c >= 'A' && c <= 'Z' || c >= 'a' && c <= 'z' || c == '.' || c == '_' || c == '-') {
			return false
		}
	}
	return true
}

func writer(c net.Conn, out chan []byte) {
	ok := true
	var buf []byte
	for s := range out {
		if len(s) == 0 {
			return
		}
		buf = append(buf[:0], s...)
		stop := false
	more:
		for {
			select {
			case m := <-out:
				if len(m) == 0 {
					stop = true
					break more
				}
				buf = append(buf, m...)
			default:
				break more
			}
		}
		if ok {
			if _, err := c.Write(buf); err != nil {
				ok = false
			}
		}
		if stop {
			return
		}
		if cap(buf) > 1<<20 {
			buf = nil
		}
	}
}

type subRef struct {
	inbox chan Cmd
	cid   int64
}

func (b *Broker) serveConn(c net.Conn, conn int64, ctl chan int, wg *sync.WaitGroup) {
	defer wg.Done()
	out := make(chan []byte, 4096)
	wdone := make(chan struct{})
	go func() { writer(c, out); close(wdone) }()
	cache := map[string]chan Cmd{}
	lookup := func(q []byte) chan Cmd {
		if in, ok := cache[string(q)]; ok {
			return in
		}
		in := b.inbox(string(q))
		cache[string(q)] = in
		return in
	}
	subs := map[int64]subRef{}
	r := bufio.NewReaderSize(c, 64*1024)
loop:
	for {
		line, err := r.ReadSlice('\n')
		if err != nil || len(line) < 2 {
			break
		}
		op := line[0]
		pos := 1
		switch op {
		case 'P':
			id := readInt(line, &pos)
			q := readWord(line, &pos)
			delay := readInt(line, &pos)
			n := readInt(line, &pos)
			if id < 0 || delay < 0 || n < 0 || !validName(q) {
				out <- []byte(fmt.Sprintf("E %d bad publish\n", id))
				break loop
			}
			in := lookup(q)
			body := make([]byte, n)
			if _, err := io.ReadFull(r, body); err != nil {
				break loop
			}
			at := int64(0)
			if delay > 0 {
				at = nowMs() + delay
			}
			in <- Cmd{kind: cPub, conn: conn, out: out, id: id, body: body, crc: crc32.ChecksumIEEE(body), at: at}
		case 'B':
			id := readInt(line, &pos)
			q := readWord(line, &pos)
			delay := readInt(line, &pos)
			k := readInt(line, &pos)
			if id < 0 || delay < 0 || k < 0 || !validName(q) {
				out <- []byte(fmt.Sprintf("E %d bad batch\n", id))
				break loop
			}
			lens := make([]int64, k)
			total := int64(0)
			for i := range lens {
				lens[i] = readInt(line, &pos)
				if lens[i] < 0 {
					out <- []byte(fmt.Sprintf("E %d bad batch\n", id))
					break loop
				}
				total += lens[i]
			}
			in := lookup(q)
			blob := make([]byte, total)
			if _, err := io.ReadFull(r, blob); err != nil {
				break loop
			}
			bodies := make([][]byte, k)
			crcs := make([]uint32, k)
			p := int64(0)
			for i, l := range lens {
				bodies[i] = blob[p : p+l : p+l]
				crcs[i] = crc32.ChecksumIEEE(bodies[i])
				p += l
			}
			at := int64(0)
			if delay > 0 {
				at = nowMs() + delay
			}
			in <- Cmd{kind: cBatch, conn: conn, out: out, id: id, bodies: bodies, crcs: crcs, at: at}
		case 'A', 'N':
			sid := readInt(line, &pos)
			var seqs []int64
			for {
				s := readInt(line, &pos)
				if s < 0 {
					break
				}
				seqs = append(seqs, s)
			}
			if sb, ok := subs[sid]; ok {
				kind := cAck
				if op == 'N' {
					kind = cNack
				}
				sb.inbox <- Cmd{kind: kind, cid: sb.cid, seqs: seqs}
			}
		case 'S':
			sid := readInt(line, &pos)
			q := readWord(line, &pos)
			g := readWord(line, &pos)
			pf := readInt(line, &pos)
			_, dup := subs[sid]
			if sid < 0 || sid >= 100000 || pf < 0 || !validName(q) || !validName(g) || dup {
				out <- []byte(fmt.Sprintf("E %d bad subscribe\n", sid))
				continue
			}
			in := lookup(q)
			cid := conn*100000 + sid
			subs[sid] = subRef{in, cid}
			in <- Cmd{kind: cSub, cid: cid, sid: sid, out: out, group: string(g), prefetch: int(pf)}
		case 'F':
			sid := readInt(line, &pos)
			mx := readInt(line, &pos)
			if sb, ok := subs[sid]; ok && mx >= 0 {
				sb.inbox <- Cmd{kind: cFetch, cid: sb.cid, max: int(mx)}
			} else {
				out <- []byte(fmt.Sprintf("F %d 0\n", sid))
			}
		case 'U':
			sid := readInt(line, &pos)
			if sb, ok := subs[sid]; ok {
				sb.inbox <- Cmd{kind: cUnsub, cid: sb.cid}
				delete(subs, sid)
			}
		case 'T':
			id := readInt(line, &pos)
			q := readWord(line, &pos)
			b.mu.Lock()
			in, ok := b.queues[string(q)]
			b.mu.Unlock()
			if ok {
				in <- Cmd{kind: cStats, out: out, id: id}
			} else {
				out <- []byte(fmt.Sprintf("E %d no such queue\n", id))
			}
		case 'L':
			id := readInt(line, &pos)
			b.mu.Lock()
			names := make([]string, 0, len(b.queues))
			for n := range b.queues {
				names = append(names, n)
			}
			b.mu.Unlock()
			sort.Strings(names)
			txt := "["
			for i, n := range names {
				if i > 0 {
					txt += ","
				}
				txt += strconv.Quote(n)
			}
			txt += "]"
			out <- []byte(fmt.Sprintf("J %d %d\n%s", id, len(txt), txt))
		case 'H':
			id := readInt(line, &pos)
			out <- []byte(fmt.Sprintf("K %d\n", id))
		case 'X':
			select {
			case ctl <- 1:
			default:
			}
		case 'Q':
			break loop
		default:
			out <- []byte("E 0 unknown command\n")
			break loop
		}
	}
	for _, sb := range subs {
		sb.inbox <- Cmd{kind: cUnsub, cid: sb.cid}
	}
	out <- nil
	<-wdone
	c.Close()
}

func main() {
	cfg := &Config{}
	var syncMode string
	var segMB int64
	flag.StringVar(&cfg.host, "host", "0.0.0.0", "")
	flag.IntVar(&cfg.port, "port", 7070, "")
	flag.StringVar(&cfg.dir, "data", "./goq-data", "")
	flag.StringVar(&syncMode, "sync", "batch", "none | batch | interval")
	flag.Int64Var(&cfg.intervalMs, "interval", 10, "")
	flag.BoolVar(&cfg.full, "full", false, "F_FULLFSYNC")
	flag.Int64Var(&segMB, "segment-mb", 64, "")
	flag.Int64Var(&cfg.visibilityMs, "visibility-ms", 30000, "")
	flag.IntVar(&cfg.maxAttempts, "max-attempts", 5, "")
	flag.Parse()
	cfg.segmentBytes = segMB << 20
	cfg.ckptBytes = 32 << 20
	switch syncMode {
	case "none":
		cfg.sync = 0
	case "batch":
		cfg.sync = 1
	case "interval":
		cfg.sync = 2
	default:
		fmt.Println("--sync: none, batch, or interval")
		os.Exit(2)
	}
	t0 := time.Now()
	os.MkdirAll(cfg.dir, 0755)
	b := &Broker{cfg: cfg, queues: map[string]chan Cmd{}}
	ents, _ := os.ReadDir(cfg.dir)
	var readies []chan int64
	for _, e := range ents {
		name := e.Name()
		if _, err := os.Stat(cfg.dir + "/" + name + "/acks.log"); err != nil || !validName([]byte(name)) {
			continue
		}
		in := make(chan Cmd, 65536)
		ready := make(chan int64, 1)
		b.queues[name] = in
		readies = append(readies, ready)
		go func() { newQueue(name, cfg, b, in).run(ready) }()
	}
	kept := int64(0)
	for _, r := range readies {
		kept += <-r
	}
	if len(readies) > 0 {
		fmt.Printf("goq: recovered %d queues (%d messages kept) in %d ms\n", len(readies), kept, time.Since(t0).Milliseconds())
	}
	l, err := net.Listen("tcp", fmt.Sprintf("%s:%d", cfg.host, cfg.port))
	if err != nil {
		fmt.Println("goq:", err)
		os.Exit(1)
	}
	fmt.Printf("goq: listening on port %d\n", l.Addr().(*net.TCPAddr).Port)
	ctl := make(chan int, 1)
	sigs := make(chan os.Signal, 1)
	signal.Notify(sigs, syscall.SIGINT, syscall.SIGTERM)
	go func() { <-sigs; select { case ctl <- 1: default: } }()
	var wg sync.WaitGroup
	var cmu sync.Mutex
	conns := map[int64]net.Conn{}
	go func() {
		conn := int64(0)
		for {
			c, err := l.Accept()
			if err != nil {
				return
			}
			c.(*net.TCPConn).SetNoDelay(true)
			conn++
			id := conn
			cmu.Lock()
			conns[id] = c
			cmu.Unlock()
			wg.Add(1)
			go func() {
				b.serveConn(c, id, ctl, &wg)
				cmu.Lock()
				delete(conns, id)
				cmu.Unlock()
			}()
		}
	}()
	<-ctl
	fmt.Println("goq: shutting down")
	l.Close()
	b.mu.Lock()
	qs := make([]chan Cmd, 0, len(b.queues))
	for _, in := range b.queues {
		qs = append(qs, in)
	}
	b.mu.Unlock()
	done := make(chan int, len(qs))
	for _, in := range qs {
		in <- Cmd{kind: cShutdown, done: done}
	}
	for range qs {
		<-done
	}
	cmu.Lock()
	for _, c := range conns {
		c.(*net.TCPConn).CloseRead()
	}
	cmu.Unlock()
	fmt.Printf("goq: stopped (%d queues flushed)\n", len(qs))
}
