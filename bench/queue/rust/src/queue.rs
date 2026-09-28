// One queue: a tokio task that owns all of the queue's state, fed by a channel of
// commands; the same design as ternq's actor.tn. The syncer is a plain thread (fsync
// blocks), like tokio's own spawn_blocking file I/O.
use crate::log::{self, Log};
use crate::Broker;
use bytes::{BufMut, Bytes, BytesMut};
use std::collections::HashMap;
use std::fmt::Write as _;
use std::fs::File;
use std::sync::Arc;
use std::time::Duration;
use tokio::sync::mpsc::{UnboundedReceiver, UnboundedSender};

pub type Out = UnboundedSender<Bytes>;

pub enum Cmd {
    Pub { conn: i64, out: Out, id: i64, body: Bytes, crc: u32, at: i64 },
    Batch { conn: i64, out: Out, id: i64, bodies: Vec<Bytes>, crcs: Vec<u32>, at: i64 },
    Dead { body: Bytes, crc: u32 },
    Sub { cid: i64, sid: i64, out: Out, group: String, prefetch: usize },
    Unsub { cid: i64 },
    Ack { cid: i64, seqs: Vec<i64> },
    Nack { cid: i64, seqs: Vec<i64> },
    Fetch { cid: i64, max: usize },
    Stats { out: Out, id: i64 },
    Synced { upto: i64 },
    Shutdown { done: tokio::sync::mpsc::UnboundedSender<i32> },
}

pub struct Config {
    pub dir: String,
    pub host: String,
    pub port: u16,
    pub sync: i32,
    pub interval_ms: i64,
    pub full: bool,
    pub segment_bytes: i64,
    pub visibility_ms: i64,
    pub max_attempts: u32,
    pub ckpt_bytes: i64,
}

struct Consumer {
    cid: i64,
    sid: i64,
    out: Out,
    prefetch: usize,
    inflight: usize,
}

#[derive(Clone, Copy)]
struct Pend {
    cid: i64, // -1 ready, -2 delayed
    attempts: u32,
}

struct Group {
    name: String,
    next: i64,
    floor: i64,
    pend: HashMap<i64, Pend>,
    ready: Vec<i64>,
    rhead: usize,
    cons: Vec<Consumer>,
    rr: usize,
    acked: i64,
    redelivered: i64,
    dead: i64,
}

impl Group {
    fn new(name: String, at: i64) -> Group {
        Group { name, next: at, floor: at, pend: HashMap::new(), ready: vec![], rhead: 0, cons: vec![], rr: 0, acked: 0, redelivered: 0, dead: 0 }
    }
    fn cons_index(&self, cid: i64) -> Option<usize> {
        self.cons.iter().position(|c| c.cid == cid)
    }
    fn release(&mut self, s: i64) {
        let p = self.pend[&s];
        self.pend.insert(s, Pend { cid: -1, attempts: p.attempts });
        self.ready.push(s);
        self.redelivered += 1;
    }
}

struct Timer {
    at: i64,
    gi: usize,
    seq: i64,
    cid: i64,
    att: u32,
}

struct AckText {
    conn: i64,
    out: Out,
    txt: BytesMut,
}

pub struct SyncJob {
    data: BytesMut,
    acks: BytesMut,
    seg: Arc<File>,
    ack: Arc<File>,
    upto: i64,
    sync: bool,
}

pub fn now_ms() -> i64 {
    std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).unwrap().as_millis() as i64
}

pub struct Queue {
    name: String,
    cfg: Arc<Config>,
    broker: Arc<Broker>,
    base: i64,
    end: i64,
    durable: i64,
    bodies: std::collections::VecDeque<Bytes>,
    ats: std::collections::VecDeque<i64>,
    groups: Vec<Group>,
    cgroup: HashMap<i64, usize>,
    lg: Log,
    wbuf: BytesMut,
    wfirst: i64,
    abuf: BytesMut,
    acks: Vec<AckText>,
    wacks: Vec<AckText>,
    syncing: bool,
    jobs: Option<std::sync::mpsc::Sender<SyncJob>>,
    tm: std::collections::VecDeque<Timer>,
    dl: std::collections::BinaryHeap<std::cmp::Reverse<(i64, i64, usize)>>,
    dead: Vec<Bytes>,
    published: i64,
    acked: i64,
    syncs: i64,
    rate_at: i64,
    rate_pub: i64,
    rate_ack: i64,
    pub_rate: i64,
    ack_rate: i64,
    stopping: bool,
    dones: Vec<tokio::sync::mpsc::UnboundedSender<i32>>,
}

fn add_ack(a: &mut Vec<AckText>, conn: i64, out: &Out, id: i64) {
    let i = match a.iter().rposition(|x| x.conn == conn) {
        Some(i) => i,
        None => {
            a.push(AckText { conn, out: out.clone(), txt: BytesMut::new() });
            a.len() - 1
        }
    };
    let _ = write!(a[i].txt, "K {id}\n");
}

fn send_acks(a: Vec<AckText>) {
    for x in a {
        let _ = x.out.send(x.txt.freeze());
    }
}

impl Queue {
    pub fn new(name: String, cfg: Arc<Config>, broker: Arc<Broker>) -> Queue {
        let dir = format!("{}/{}", cfg.dir, name);
        let r = log::recover(&dir);
        let lg = Log::open(&dir, r.segs, r.end, r.last_size);
        let mut q = Queue {
            name, cfg: cfg.clone(), broker, base: r.base, end: r.end, durable: r.end,
            bodies: r.bodies.into(), ats: r.ats.into(), groups: vec![], cgroup: HashMap::new(), lg,
            wbuf: BytesMut::new(), wfirst: r.end, abuf: BytesMut::new(), acks: vec![], wacks: vec![],
            syncing: false, jobs: None, tm: Default::default(), dl: Default::default(), dead: vec![],
            published: 0, acked: 0, syncs: 0, rate_at: now_ms(), rate_pub: 0, rate_ack: 0, pub_rate: 0, ack_rate: 0,
            stopping: false, dones: vec![],
        };
        for rg in r.groups {
            let mut g = Group::new(rg.name, rg.next);
            g.floor = rg.floor;
            for s in rg.unacked {
                g.pend.insert(s, Pend { cid: -1, attempts: 1 });
                g.ready.push(s);
            }
            q.groups.push(g);
        }
        let t = q.ckpt_text();
        q.lg.checkpoint(&t, cfg.full);
        q
    }

    fn ckpt_text(&self) -> Vec<u8> {
        let mut out = String::new();
        for g in &self.groups {
            let _ = write!(out, "G {} {} {}", g.name, g.floor, g.next);
            let mut keys: Vec<i64> = g.pend.keys().copied().collect();
            keys.sort_unstable();
            for s in keys {
                let _ = write!(out, " {s}");
            }
            out.push('\n');
        }
        out.into_bytes()
    }

    pub async fn run(mut self, me: UnboundedSender<Cmd>, mut inbox: UnboundedReceiver<Cmd>, ready: tokio::sync::oneshot::Sender<i64>) {
        let _ = ready.send(self.end - self.base);
        let (jtx, jrx) = std::sync::mpsc::channel::<SyncJob>();
        self.jobs = Some(jtx);
        let cfg = self.cfg.clone();
        std::thread::spawn(move || syncer(jrx, me, cfg));
        loop {
            let now = now_ms();
            let wait = self.next_timer(now);
            let got = if wait < 0 {
                inbox.recv().await
            } else {
                match tokio::time::timeout(Duration::from_millis(wait as u64), inbox.recv()).await {
                    Ok(c) => c,
                    Err(_) => None,
                }
            };
            if let Some(c) = got {
                self.handle(c);
                for _ in 0..4096 {
                    match inbox.try_recv() {
                        Ok(c) => self.handle(c),
                        Err(_) => break,
                    }
                }
            }
            let now = now_ms();
            self.fire_timers(now);
            for gi in 0..self.groups.len() {
                self.pump(gi, now);
            }
            if !self.dead.is_empty() {
                self.dead_letter();
            }
            self.advance();
            self.flush();
            if now - self.rate_at >= 1000 {
                self.pub_rate = (self.published - self.rate_pub) * 1000 / (now - self.rate_at);
                self.ack_rate = (self.acked - self.rate_ack) * 1000 / (now - self.rate_at);
                self.rate_pub = self.published;
                self.rate_ack = self.acked;
                self.rate_at = now;
            }
            if self.stopping && !self.syncing && self.wbuf.is_empty() && self.abuf.is_empty() {
                let t = self.ckpt_text();
                self.lg.checkpoint(&t, self.cfg.full);
                self.jobs = None;
                for d in self.dones.drain(..) {
                    let _ = d.send(1);
                }
                return;
            }
        }
    }

    fn handle(&mut self, c: Cmd) {
        match c {
            Cmd::Pub { conn, out, id, body, crc, at } => {
                self.append(body, crc, at);
                add_ack(&mut self.acks, conn, &out, id);
            }
            Cmd::Batch { conn, out, id, bodies, crcs, at } => {
                for (b, c) in bodies.into_iter().zip(crcs) {
                    self.append(b, c, at);
                }
                add_ack(&mut self.acks, conn, &out, id);
            }
            Cmd::Dead { body, crc } => self.append(body, crc, 0),
            Cmd::Sub { cid, sid, out, group, prefetch } => self.subscribe(cid, sid, out, group, prefetch),
            Cmd::Unsub { cid } => self.unsubscribe(cid),
            Cmd::Ack { cid, seqs } => self.ack(cid, &seqs),
            Cmd::Nack { cid, seqs } => self.nack(cid, &seqs),
            Cmd::Fetch { cid, max } => self.fetch(cid, max),
            Cmd::Stats { out, id } => {
                let txt = self.stats();
                let _ = out.send(Bytes::from(format!("J {id} {}\n{txt}", txt.len())));
            }
            Cmd::Synced { upto } => {
                self.syncs += 1;
                self.durable = upto;
                self.syncing = false;
                send_acks(std::mem::take(&mut self.wacks));
            }
            Cmd::Shutdown { done } => {
                self.stopping = true;
                self.dones.push(done);
            }
        }
    }

    fn append(&mut self, body: Bytes, crc: u32, at: i64) {
        let seq = self.end;
        self.end += 1;
        if self.wbuf.is_empty() {
            self.wfirst = seq;
        }
        let _ = write!(self.wbuf, "{seq} {at} {} {crc}\n", body.len());
        self.wbuf.put_slice(&body);
        self.bodies.push_back(body);
        self.ats.push_back(at);
        self.published += 1;
    }

    fn flush(&mut self) {
        if self.syncing {
            return;
        }
        if self.lg.ack_size > self.cfg.ckpt_bytes {
            let t = self.ckpt_text();
            self.lg.checkpoint(&t, self.cfg.full);
        }
        if self.wbuf.is_empty() && self.abuf.is_empty() {
            return;
        }
        if !self.wbuf.is_empty() && self.lg.seg_size >= self.cfg.segment_bytes {
            self.lg.roll(self.wfirst);
        }
        self.lg.seg_size += self.wbuf.len() as i64;
        self.lg.ack_size += self.abuf.len() as i64;
        let data = std::mem::take(&mut self.wbuf);
        let acks = std::mem::take(&mut self.abuf);
        // (with no fsync the syncer only writes; batching the writes the same way still pays)
        let sync = !data.is_empty() && self.cfg.sync != 0;
        let job = SyncJob { data, acks, seg: self.lg.seg.clone(), ack: self.lg.ack.clone(), upto: self.end, sync };
        let _ = self.jobs.as_ref().unwrap().send(job);
        self.wacks = std::mem::take(&mut self.acks);
        self.syncing = true;
    }

    fn subscribe(&mut self, cid: i64, sid: i64, out: Out, group: String, prefetch: usize) {
        let gi = match self.groups.iter().position(|g| g.name == group) {
            Some(gi) => gi,
            None => {
                let _ = write!(self.abuf, "G {group} {}\n", self.base);
                self.groups.push(Group::new(group, self.base));
                self.groups.len() - 1
            }
        };
        self.groups[gi].cons.push(Consumer { cid, sid, out, prefetch, inflight: 0 });
        self.cgroup.insert(cid, gi);
    }

    fn unsubscribe(&mut self, cid: i64) {
        let Some(gi) = self.cgroup.remove(&cid) else { return };
        let g = &mut self.groups[gi];
        let Some(ci) = g.cons_index(cid) else { return };
        g.cons.remove(ci);
        let mut held: Vec<i64> = g.pend.iter().filter(|(_, p)| p.cid == cid).map(|(s, _)| *s).collect();
        held.sort_unstable();
        for s in held {
            g.release(s);
        }
    }

    fn ack(&mut self, cid: i64, seqs: &[i64]) {
        let Some(&gi) = self.cgroup.get(&cid) else { return };
        let g = &mut self.groups[gi];
        let ci = g.cons_index(cid);
        let mut line = String::with_capacity(16 + seqs.len() * 8);
        let _ = write!(line, "A {}", g.name);
        let mut n = 0;
        for &s in seqs {
            let Some(p) = g.pend.remove(&s) else { continue };
            if p.cid == cid && ci.is_some() {
                g.cons[ci.unwrap()].inflight -= 1;
            } else if p.cid >= 0 {
                if let Some(hi) = g.cons_index(p.cid) {
                    g.cons[hi].inflight -= 1;
                }
            }
            let _ = write!(line, " {s}");
            n += 1;
        }
        if n > 0 {
            g.acked += n;
            self.acked += n;
            line.push('\n');
            self.abuf.put_slice(line.as_bytes());
        }
    }

    fn nack(&mut self, cid: i64, seqs: &[i64]) {
        let Some(&gi) = self.cgroup.get(&cid) else { return };
        let g = &mut self.groups[gi];
        let ci = g.cons_index(cid);
        for &s in seqs {
            if matches!(g.pend.get(&s), Some(p) if p.cid == cid) {
                if let Some(ci) = ci {
                    g.cons[ci].inflight -= 1;
                }
                g.release(s);
            }
        }
    }

    fn fetch(&mut self, cid: i64, max: usize) {
        let Some(&gi) = self.cgroup.get(&cid) else { return };
        let Some(ci) = self.groups[gi].cons_index(cid) else { return };
        let mut frame = BytesMut::new();
        let k = self.deliver(gi, ci, max, now_ms(), &mut frame);
        let c = &self.groups[gi].cons[ci];
        let _ = write!(frame, "F {} {k}\n", c.sid);
        let _ = c.out.send(frame.freeze());
    }

    fn take_next(&mut self, gi: usize, now: i64) -> i64 {
        let g = &mut self.groups[gi];
        while g.rhead < g.ready.len() {
            let s = g.ready[g.rhead];
            g.rhead += 1;
            if matches!(g.pend.get(&s), Some(p) if p.cid == -1) {
                return s;
            }
        }
        if g.rhead > 0 {
            g.ready.clear();
            g.rhead = 0;
        }
        while g.next < self.durable {
            let s = g.next;
            g.next += 1;
            let at = self.ats[(s - self.base) as usize];
            if at > now {
                g.pend.insert(s, Pend { cid: -2, attempts: 0 });
                self.dl.push(std::cmp::Reverse((at, s, gi)));
                continue;
            }
            g.pend.insert(s, Pend { cid: -1, attempts: 0 });
            return s;
        }
        -1
    }

    fn deliver(&mut self, gi: usize, ci: usize, max: usize, now: i64, frame: &mut BytesMut) -> usize {
        let (cid, sid) = (self.groups[gi].cons[ci].cid, self.groups[gi].cons[ci].sid);
        let deadline = now + self.cfg.visibility_ms;
        let mut k = 0;
        while k < max {
            let s = self.take_next(gi, now);
            if s < 0 {
                break;
            }
            let g = &mut self.groups[gi];
            let att = g.pend[&s].attempts + 1;
            let body = &self.bodies[(s - self.base) as usize];
            if att > self.cfg.max_attempts {
                g.pend.remove(&s);
                g.dead += 1;
                g.acked += 1;
                self.dead.push(body.clone());
                continue;
            }
            g.pend.insert(s, Pend { cid, attempts: att });
            self.tm.push_back(Timer { at: deadline, gi, seq: s, cid, att });
            let _ = write!(frame, "M {sid} {s} {att} {}\n", body.len());
            frame.put_slice(body);
            k += 1;
        }
        self.groups[gi].cons[ci].inflight += k;
        k
    }

    fn has_work(&self, gi: usize) -> bool {
        let g = &self.groups[gi];
        g.rhead < g.ready.len() || g.next < self.durable
    }

    fn pump(&mut self, gi: usize, now: i64) {
        let nc = self.groups[gi].cons.len();
        let mut idle = 0;
        while idle < nc && self.has_work(gi) {
            let g = &mut self.groups[gi];
            if g.rr >= nc {
                g.rr = 0;
            }
            let ci = g.rr;
            g.rr += 1;
            let c = &g.cons[ci];
            if c.inflight >= c.prefetch {
                idle += 1;
                continue;
            }
            let room = c.prefetch - c.inflight;
            idle = 0;
            let mut frame = BytesMut::new();
            let k = self.deliver(gi, ci, room, now, &mut frame);
            if k > 0 {
                let _ = self.groups[gi].cons[ci].out.send(frame.freeze());
            }
        }
    }

    fn dead_letter(&mut self) {
        let dead = std::mem::take(&mut self.dead);
        if !self.name.ends_with(".dlq") {
            let dlq = self.broker.inbox(&format!("{}.dlq", self.name));
            for b in dead {
                let crc = crc32fast::hash(&b);
                let _ = dlq.send(Cmd::Dead { body: b, crc });
            }
        }
    }

    fn next_timer(&self, now: i64) -> i64 {
        let mut t = self.tm.front().map(|t| t.at).unwrap_or(-1);
        if let Some(std::cmp::Reverse((at, _, _))) = self.dl.peek() {
            if t < 0 || *at < t {
                t = *at;
            }
        }
        if t < 0 { -1 } else if t <= now { 0 } else { t - now }
    }

    fn fire_timers(&mut self, now: i64) {
        while matches!(self.tm.front(), Some(t) if t.at <= now) {
            let t = self.tm.pop_front().unwrap();
            let g = &mut self.groups[t.gi];
            if matches!(g.pend.get(&t.seq), Some(p) if p.cid == t.cid && p.attempts == t.att) {
                if let Some(ci) = g.cons_index(t.cid) {
                    g.cons[ci].inflight -= 1;
                }
                g.release(t.seq);
            }
        }
        while matches!(self.dl.peek(), Some(std::cmp::Reverse((at, _, _))) if *at <= now) {
            let std::cmp::Reverse((_, s, gi)) = self.dl.pop().unwrap();
            let g = &mut self.groups[gi];
            if matches!(g.pend.get(&s), Some(p) if p.cid == -2) {
                g.pend.insert(s, Pend { cid: -1, attempts: 0 });
                g.ready.push(s);
            }
        }
    }

    fn advance(&mut self) {
        if self.groups.is_empty() {
            return;
        }
        let mut low = self.end;
        for g in &mut self.groups {
            let mut f = g.floor;
            while f < g.next && !g.pend.contains_key(&f) {
                f += 1;
            }
            g.floor = f;
            low = low.min(f);
        }
        // a VecDeque frees its front in place (Rust's natural choice; ternq slices)
        while self.base < low {
            self.bodies.pop_front();
            self.ats.pop_front();
            self.base += 1;
        }
        if self.lg.segs.len() > 1 && self.lg.segs[1] <= low {
            self.lg.drop_segments(low);
        }
    }

    fn stats(&self) -> String {
        let mut gs = String::new();
        for (i, g) in self.groups.iter().enumerate() {
            let infl = g.pend.values().filter(|p| p.cid >= 0).count() as i64;
            let backlog = self.end - g.next + g.pend.len() as i64 - infl;
            if i > 0 {
                gs.push(',');
            }
            let _ = write!(gs, "{{\"name\":{:?},\"consumers\":{},\"backlog\":{backlog},\"inflight\":{infl},\"acked\":{},\"redelivered\":{},\"dead_lettered\":{}}}",
                g.name, g.cons.len(), g.acked, g.redelivered, g.dead);
        }
        format!("{{\"queue\":{:?},\"published\":{},\"first_seq\":{},\"next_seq\":{},\"in_memory\":{},\"segments\":{},\"syncs\":{},\"publish_rate\":{},\"ack_rate\":{},\"groups\":[{gs}]}}",
            self.name, self.published, self.base, self.end, self.bodies.len(), self.lg.segs.len(), self.syncs, self.pub_rate, self.ack_rate)
    }
}

fn syncer(jobs: std::sync::mpsc::Receiver<SyncJob>, back: UnboundedSender<Cmd>, cfg: Arc<Config>) {
    let mut last = 0i64;
    for j in jobs {
        log::write_all(&j.seg, &j.data);
        log::write_all(&j.ack, &j.acks);
        if j.sync {
            if cfg.sync == 2 {
                let wait = last + cfg.interval_ms - now_ms();
                if wait > 0 {
                    std::thread::sleep(Duration::from_millis(wait as u64));
                }
            }
            if !log::sync_file(&j.seg, cfg.full) {
                log::fatal("fsync failed");
            }
            last = now_ms();
        }
        let _ = back.send(Cmd::Synced { upto: j.upto });
    }
}
