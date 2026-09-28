package main

// One queue: a goroutine that owns all of the queue's state, fed by a channel of
// commands; the same design as ternq's actor.tn (group commit through a syncer
// goroutine, FIFO visibility timers, a heap for delayed messages).

import (
	"encoding/json"
	"fmt"
	"hash/crc32"
	"os"
	"sort"
	"strconv"
	"strings"
	"time"
)

type CmdKind int

const (
	cPub CmdKind = iota
	cBatch
	cDead
	cSub
	cUnsub
	cAck
	cNack
	cFetch
	cStats
	cSynced
	cShutdown
)

type Cmd struct {
	kind     CmdKind
	conn     int64
	out      chan []byte
	id       int64
	body     []byte
	bodies   [][]byte
	crc      uint32
	crcs     []uint32
	at       int64
	cid      int64
	sid      int64
	group    string
	prefetch int
	seqs     []int64
	max      int
	upto     int64
	done     chan int
}

type Consumer struct {
	cid, sid int64
	out      chan []byte
	prefetch int
	inflight int
}

type Pend struct {
	cid      int64 // -1 ready, -2 delayed
	attempts int
}

type Group struct {
	name        string
	next, floor int64
	pend        map[int64]Pend
	ready       []int64
	rhead       int
	cons        []Consumer
	rr          int
	acked       int64
	redelivered int64
	dead        int64
}

type Timer struct {
	at   int64
	gi   int
	seq  int64
	cid  int64
	att  int
}

type Delay struct {
	at  int64
	seq int64
	gi  int
}

type ackText struct {
	conn int64
	out  chan []byte
	txt  []byte
}

type SyncJob struct {
	data, acks []byte
	seg, ack   *os.File
	upto       int64
	sync       bool
}

type Queue struct {
	name    string
	cfg     *Config
	b       *Broker
	inbox   chan Cmd
	base    int64
	end     int64
	durable int64
	freed   int64
	bodies  [][]byte
	ats     []int64
	groups  []*Group
	cgroup  map[int64]int
	lg      *Log
	wbuf    []byte
	wfirst  int64
	abuf    []byte
	acks    []ackText
	wacks   []ackText
	syncing bool
	jobs    chan SyncJob
	tm      []Timer
	tmHead  int
	dl      []Delay
	dead    [][]byte

	published, acked, syncs      int64
	rateAt, ratePub, rateAck     int64
	pubRate, ackRate             int64
	stopping                     bool
	dones                        []chan int
}

func nowMs() int64 { return time.Now().UnixMilli() }

func newQueue(name string, cfg *Config, b *Broker, inbox chan Cmd) *Queue {
	dir := cfg.dir + "/" + name
	r := recoverQueue(dir)
	q := &Queue{name: name, cfg: cfg, b: b, inbox: inbox, base: r.base, end: r.end, durable: r.end, freed: r.base,
		bodies: r.bodies, ats: r.ats, cgroup: map[int64]int{}, wfirst: r.end,
		jobs: make(chan SyncJob, 1), rateAt: nowMs()}
	q.lg = openLog(dir, r.segs, r.end, r.lastSize)
	for _, rg := range r.groups {
		g := &Group{name: rg.name, next: rg.next, floor: rg.floor, pend: map[int64]Pend{}}
		for _, s := range rg.unacked {
			g.pend[s] = Pend{-1, 1}
			g.ready = append(g.ready, s)
		}
		q.groups = append(q.groups, g)
	}
	q.lg.checkpoint(q.ckptText(), cfg.full)
	return q
}

func (q *Queue) ckptText() []byte {
	var sb strings.Builder
	for _, g := range q.groups {
		fmt.Fprintf(&sb, "G %s %d %d", g.name, g.floor, g.next)
		keys := make([]int64, 0, len(g.pend))
		for s := range g.pend {
			keys = append(keys, s)
		}
		sort.Slice(keys, func(i, j int) bool { return keys[i] < keys[j] })
		for _, s := range keys {
			sb.WriteString(" ")
			sb.WriteString(strconv.FormatInt(s, 10))
		}
		sb.WriteString("\n")
	}
	return []byte(sb.String())
}

func (q *Queue) run(ready chan int64) {
	ready <- q.end - q.base
	go q.syncer()
	timer := time.NewTimer(time.Hour)
	timer.Stop()
	for {
		now := nowMs()
		wait := q.nextTimer(now)
		var c Cmd
		got := false
		if wait < 0 {
			c = <-q.inbox
			got = true
		} else {
			timer.Reset(time.Duration(wait) * time.Millisecond)
			select {
			case c = <-q.inbox:
				got = true
				if !timer.Stop() {
					select {
					case <-timer.C:
					default:
					}
				}
			case <-timer.C:
			}
		}
		if got {
			q.handle(&c)
		drain:
			for n := 0; n < 4096; n++ {
				select {
				case c = <-q.inbox:
					q.handle(&c)
				default:
					break drain
				}
			}
		}
		now = nowMs()
		q.fireTimers(now)
		for gi := range q.groups {
			q.pump(gi, now)
		}
		if len(q.dead) > 0 {
			q.deadLetter()
		}
		q.advance()
		q.flush()
		if now-q.rateAt >= 1000 {
			q.pubRate = (q.published - q.ratePub) * 1000 / (now - q.rateAt)
			q.ackRate = (q.acked - q.rateAck) * 1000 / (now - q.rateAt)
			q.ratePub, q.rateAck, q.rateAt = q.published, q.acked, now
		}
		if q.stopping && !q.syncing && len(q.wbuf) == 0 && len(q.abuf) == 0 {
			q.lg.checkpoint(q.ckptText(), q.cfg.full)
			q.lg.close()
			close(q.jobs)
			for _, d := range q.dones {
				d <- 1
			}
			return
		}
	}
}

func (q *Queue) handle(c *Cmd) {
	switch c.kind {
	case cPub:
		q.append(c.body, c.crc, c.at)
		q.acks = addAck(q.acks, c.conn, c.out, c.id)
	case cBatch:
		for i := range c.bodies {
			q.append(c.bodies[i], c.crcs[i], c.at)
		}
		q.acks = addAck(q.acks, c.conn, c.out, c.id)
	case cDead:
		q.append(c.body, c.crc, 0)
	case cSub:
		q.subscribe(c)
	case cUnsub:
		q.unsubscribe(c.cid)
	case cAck:
		q.ack(c.cid, c.seqs)
	case cNack:
		q.nack(c.cid, c.seqs)
	case cFetch:
		q.fetch(c.cid, c.max)
	case cStats:
		txt, _ := json.Marshal(q.stats())
		c.out <- append([]byte(fmt.Sprintf("J %d %d\n", c.id, len(txt))), txt...)
	case cSynced:
		q.syncs++
		q.durable = c.upto
		q.syncing = false
		sendAcks(q.wacks)
		q.wacks = nil
	case cShutdown:
		q.stopping = true
		q.dones = append(q.dones, c.done)
	}
}

func (q *Queue) append(body []byte, crc uint32, at int64) {
	seq := q.end
	q.end++
	if len(q.wbuf) == 0 {
		q.wfirst = seq
	}
	q.wbuf = strconv.AppendInt(q.wbuf, seq, 10)
	q.wbuf = append(q.wbuf, ' ')
	q.wbuf = strconv.AppendInt(q.wbuf, at, 10)
	q.wbuf = append(q.wbuf, ' ')
	q.wbuf = strconv.AppendInt(q.wbuf, int64(len(body)), 10)
	q.wbuf = append(q.wbuf, ' ')
	q.wbuf = strconv.AppendUint(q.wbuf, uint64(crc), 10)
	q.wbuf = append(q.wbuf, '\n')
	q.wbuf = append(q.wbuf, body...)
	q.bodies = append(q.bodies, body)
	q.ats = append(q.ats, at)
	q.published++
}

func addAck(a []ackText, conn int64, out chan []byte, id int64) []ackText {
	i := len(a) - 1
	for i >= 0 && a[i].conn != conn {
		i--
	}
	if i < 0 {
		a = append(a, ackText{conn: conn, out: out})
		i = len(a) - 1
	}
	t := append(a[i].txt, 'K', ' ')
	t = strconv.AppendInt(t, id, 10)
	a[i].txt = append(t, '\n')
	return a
}

func sendAcks(a []ackText) {
	for _, x := range a {
		x.out <- x.txt
	}
}

func (q *Queue) flush() {
	if q.syncing {
		return
	}
	if q.lg.ackSize > q.cfg.ckptBytes {
		q.lg.checkpoint(q.ckptText(), q.cfg.full)
	}
	if len(q.wbuf) == 0 && len(q.abuf) == 0 {
		return
	}
	if len(q.wbuf) > 0 && q.lg.segSize >= q.cfg.segmentBytes {
		q.lg.roll(q.wfirst)
	}
	q.lg.segSize += int64(len(q.wbuf))
	q.lg.ackSize += int64(len(q.abuf))
	// (with no fsync the syncer only writes; batching the writes the same way still pays)
	q.jobs <- SyncJob{q.wbuf, q.abuf, q.lg.seg, q.lg.ack, q.end, len(q.wbuf) > 0 && q.cfg.sync != 0}
	q.wacks = q.acks
	q.syncing = true
	q.wbuf = nil
	q.abuf = nil
	q.acks = nil
}

func (q *Queue) syncer() {
	last := int64(0)
	for j := range q.jobs {
		writeAll(j.seg, j.data)
		writeAll(j.ack, j.acks)
		if j.sync {
			if q.cfg.sync == 2 {
				if wait := last + q.cfg.intervalMs - nowMs(); wait > 0 {
					time.Sleep(time.Duration(wait) * time.Millisecond)
				}
			}
			if err := syncFile(j.seg, q.cfg.full); err != nil {
				fatal("fsync failed")
			}
			last = nowMs()
		}
		q.inbox <- Cmd{kind: cSynced, upto: j.upto}
	}
}

func (q *Queue) groupIndex(name string) int {
	for i, g := range q.groups {
		if g.name == name {
			return i
		}
	}
	return -1
}

func (g *Group) consIndex(cid int64) int {
	for i := range g.cons {
		if g.cons[i].cid == cid {
			return i
		}
	}
	return -1
}

func (q *Queue) subscribe(c *Cmd) {
	gi := q.groupIndex(c.group)
	if gi < 0 {
		gi = len(q.groups)
		q.groups = append(q.groups, &Group{name: c.group, next: q.freed, floor: q.freed, pend: map[int64]Pend{}})
		q.abuf = append(q.abuf, fmt.Sprintf("G %s %d\n", c.group, q.freed)...)
	}
	q.groups[gi].cons = append(q.groups[gi].cons, Consumer{cid: c.cid, sid: c.sid, out: c.out, prefetch: c.prefetch})
	q.cgroup[c.cid] = gi
}

func (g *Group) release(s int64) {
	p := g.pend[s]
	g.pend[s] = Pend{-1, p.attempts}
	g.ready = append(g.ready, s)
	g.redelivered++
}

func (q *Queue) unsubscribe(cid int64) {
	gi, ok := q.cgroup[cid]
	if !ok {
		return
	}
	delete(q.cgroup, cid)
	g := q.groups[gi]
	ci := g.consIndex(cid)
	if ci < 0 {
		return
	}
	g.cons = append(g.cons[:ci:ci], g.cons[ci+1:]...)
	var held []int64
	for s, p := range g.pend {
		if p.cid == cid {
			held = append(held, s)
		}
	}
	sort.Slice(held, func(i, j int) bool { return held[i] < held[j] })
	for _, s := range held {
		g.release(s)
	}
}

func (q *Queue) ack(cid int64, seqs []int64) {
	gi, ok := q.cgroup[cid]
	if !ok {
		return
	}
	g := q.groups[gi]
	ci := g.consIndex(cid)
	line := append([]byte("A "), g.name...)
	n := 0
	for _, s := range seqs {
		p, ok := g.pend[s]
		if !ok {
			continue
		}
		if p.cid == cid && ci >= 0 {
			g.cons[ci].inflight--
		} else if p.cid >= 0 {
			if hi := g.consIndex(p.cid); hi >= 0 {
				g.cons[hi].inflight--
			}
		}
		delete(g.pend, s)
		line = append(line, ' ')
		line = strconv.AppendInt(line, s, 10)
		n++
	}
	if n > 0 {
		g.acked += int64(n)
		q.acked += int64(n)
		q.abuf = append(append(q.abuf, line...), '\n')
	}
}

func (q *Queue) nack(cid int64, seqs []int64) {
	gi, ok := q.cgroup[cid]
	if !ok {
		return
	}
	g := q.groups[gi]
	ci := g.consIndex(cid)
	for _, s := range seqs {
		if p, ok := g.pend[s]; ok && p.cid == cid {
			if ci >= 0 {
				g.cons[ci].inflight--
			}
			g.release(s)
		}
	}
}

func (q *Queue) fetch(cid int64, max int) {
	gi, ok := q.cgroup[cid]
	if !ok {
		return
	}
	g := q.groups[gi]
	ci := g.consIndex(cid)
	if ci < 0 {
		return
	}
	frame, k := q.deliver(gi, ci, max, nowMs(), nil)
	frame = append(frame, fmt.Sprintf("F %d %d\n", g.cons[ci].sid, k)...)
	g.cons[ci].out <- frame
}

func (q *Queue) takeNext(g *Group, gi int, now int64) int64 {
	for g.rhead < len(g.ready) {
		s := g.ready[g.rhead]
		g.rhead++
		if p, ok := g.pend[s]; ok && p.cid == -1 {
			return s
		}
	}
	if g.rhead > 0 {
		g.ready = g.ready[:0]
		g.rhead = 0
	}
	for g.next < q.durable {
		s := g.next
		g.next++
		at := q.ats[s-q.base]
		if at > now {
			g.pend[s] = Pend{-2, 0}
			q.delayPush(Delay{at, s, gi})
			continue
		}
		g.pend[s] = Pend{-1, 0}
		return s
	}
	return -1
}

func (q *Queue) hasWork(g *Group) bool { return g.rhead < len(g.ready) || g.next < q.durable }

// deliver up to max messages to consumer ci, appending "M" frames to frame
func (q *Queue) deliver(gi, ci, max int, now int64, frame []byte) ([]byte, int) {
	g := q.groups[gi]
	cid, sid := g.cons[ci].cid, g.cons[ci].sid
	deadline := now + q.cfg.visibilityMs
	k := 0
	for k < max {
		s := q.takeNext(g, gi, now)
		if s < 0 {
			break
		}
		att := g.pend[s].attempts + 1
		body := q.bodies[s-q.base]
		if att > q.cfg.maxAttempts {
			delete(g.pend, s)
			g.dead++
			g.acked++
			q.dead = append(q.dead, body)
			continue
		}
		g.pend[s] = Pend{cid, att}
		q.tm = append(q.tm, Timer{deadline, gi, s, cid, att})
		frame = append(frame, 'M', ' ')
		frame = strconv.AppendInt(frame, sid, 10)
		frame = append(frame, ' ')
		frame = strconv.AppendInt(frame, s, 10)
		frame = append(frame, ' ')
		frame = strconv.AppendInt(frame, int64(att), 10)
		frame = append(frame, ' ')
		frame = strconv.AppendInt(frame, int64(len(body)), 10)
		frame = append(frame, '\n')
		frame = append(frame, body...)
		k++
	}
	g.cons[ci].inflight += k
	return frame, k
}

func (q *Queue) pump(gi int, now int64) {
	g := q.groups[gi]
	nc := len(g.cons)
	idle := 0
	for idle < nc && q.hasWork(g) {
		if g.rr >= nc {
			g.rr = 0
		}
		ci := g.rr
		g.rr++
		room := g.cons[ci].prefetch - g.cons[ci].inflight
		if room <= 0 {
			idle++
			continue
		}
		idle = 0
		frame, k := q.deliver(gi, ci, room, now, nil)
		if k > 0 {
			g.cons[ci].out <- frame
		}
	}
}

func (q *Queue) deadLetter() {
	if !strings.HasSuffix(q.name, ".dlq") {
		dlq := q.b.inbox(q.name + ".dlq")
		for _, b := range q.dead {
			dlq <- Cmd{kind: cDead, body: b, crc: crc32.ChecksumIEEE(b)}
		}
	}
	q.dead = nil
}

func (q *Queue) nextTimer(now int64) int64 {
	t := int64(-1)
	if q.tmHead < len(q.tm) {
		t = q.tm[q.tmHead].at
	}
	if len(q.dl) > 0 && (t < 0 || q.dl[0].at < t) {
		t = q.dl[0].at
	}
	if t < 0 {
		return -1
	}
	if t <= now {
		return 0
	}
	return t - now
}

func (q *Queue) fireTimers(now int64) {
	for q.tmHead < len(q.tm) && q.tm[q.tmHead].at <= now {
		t := q.tm[q.tmHead]
		q.tmHead++
		g := q.groups[t.gi]
		if p, ok := g.pend[t.seq]; ok && p.cid == t.cid && p.attempts == t.att {
			if ci := g.consIndex(t.cid); ci >= 0 {
				g.cons[ci].inflight--
			}
			g.release(t.seq)
		}
	}
	if q.tmHead > 4096 && q.tmHead*2 > len(q.tm) {
		q.tm = append([]Timer(nil), q.tm[q.tmHead:]...)
		q.tmHead = 0
	}
	for len(q.dl) > 0 && q.dl[0].at <= now {
		d := q.dl[0]
		q.delayPop()
		g := q.groups[d.gi]
		if p, ok := g.pend[d.seq]; ok && p.cid == -2 {
			g.pend[d.seq] = Pend{-1, 0}
			g.ready = append(g.ready, d.seq)
		}
	}
}

func (q *Queue) delayPush(d Delay) {
	q.dl = append(q.dl, d)
	i := len(q.dl) - 1
	for i > 0 {
		p := (i - 1) / 2
		if q.dl[p].at <= q.dl[i].at {
			break
		}
		q.dl[p], q.dl[i] = q.dl[i], q.dl[p]
		i = p
	}
}

func (q *Queue) delayPop() {
	n := len(q.dl) - 1
	q.dl[0] = q.dl[n]
	q.dl = q.dl[:n]
	i := 0
	for {
		l := 2*i + 1
		if l >= n {
			break
		}
		m := l
		if l+1 < n && q.dl[l+1].at < q.dl[l].at {
			m = l + 1
		}
		if q.dl[i].at <= q.dl[m].at {
			break
		}
		q.dl[i], q.dl[m] = q.dl[m], q.dl[i]
		i = m
	}
}

func (q *Queue) advance() {
	if len(q.groups) == 0 {
		return
	}
	low := q.end
	for _, g := range q.groups {
		f := g.floor
		for f < g.next {
			if _, ok := g.pend[f]; ok {
				break
			}
			f++
		}
		g.floor = f
		if f < low {
			low = f
		}
	}
	for ; q.freed < low; q.freed++ {
		q.bodies[q.freed-q.base] = nil // free the body now; compact the slice now and then
	}
	dead := low - q.base
	if dead > 1024 && dead*2 > int64(len(q.bodies)) {
		q.bodies = append([][]byte(nil), q.bodies[dead:]...)
		q.ats = append([]int64(nil), q.ats[dead:]...)
		q.base = low
	}
	if len(q.lg.segs) > 1 && q.lg.segs[1] <= low {
		q.lg.dropSegments(low)
	}
}

type GroupStats struct {
	Name         string `json:"name"`
	Consumers    int    `json:"consumers"`
	Backlog      int64  `json:"backlog"`
	Inflight     int64  `json:"inflight"`
	Acked        int64  `json:"acked"`
	Redelivered  int64  `json:"redelivered"`
	DeadLettered int64  `json:"dead_lettered"`
}

type QueueStats struct {
	Queue       string       `json:"queue"`
	Published   int64        `json:"published"`
	FirstSeq    int64        `json:"first_seq"`
	NextSeq     int64        `json:"next_seq"`
	InMemory    int          `json:"in_memory"`
	Segments    int          `json:"segments"`
	Syncs       int64        `json:"syncs"`
	PublishRate int64        `json:"publish_rate"`
	AckRate     int64        `json:"ack_rate"`
	Groups      []GroupStats `json:"groups"`
}

func (q *Queue) stats() QueueStats {
	gs := []GroupStats{}
	for _, g := range q.groups {
		infl := int64(0)
		for _, p := range g.pend {
			if p.cid >= 0 {
				infl++
			}
		}
		backlog := q.end - g.next + int64(len(g.pend)) - infl
		gs = append(gs, GroupStats{g.name, len(g.cons), backlog, infl, g.acked, g.redelivered, g.dead})
	}
	return QueueStats{q.name, q.published, q.base, q.end, len(q.bodies), len(q.lg.segs), q.syncs, q.pubRate, q.ackRate, gs}
}
