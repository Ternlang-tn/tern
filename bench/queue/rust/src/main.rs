// rustq: the ternq broker's design and protocol in Rust + tokio, for the benchmarks
// in bench/queue. Same wire protocol (examples/queue/broker/server.tn), same log
// format, same group commit and fsync policy. Flags match ternq's.
mod log;
mod queue;

use bytes::{Bytes, BytesMut};
use log::{read_int, read_word};
use queue::{Cmd, Config, Out, Queue};
use std::collections::HashMap;
use std::sync::{Arc, Mutex};
use tokio::io::{AsyncBufReadExt, AsyncReadExt, AsyncWriteExt, BufReader};
use tokio::net::{TcpListener, TcpStream};
use tokio::sync::mpsc::{unbounded_channel, UnboundedReceiver, UnboundedSender};

pub struct Broker {
    cfg: Arc<Config>,
    queues: Mutex<HashMap<String, UnboundedSender<Cmd>>>,
    me: std::sync::Weak<Broker>,
}

impl Broker {
    pub fn inbox(&self, name: &str) -> UnboundedSender<Cmd> {
        let mut qs = self.queues.lock().unwrap();
        if let Some(q) = qs.get(name) {
            return q.clone();
        }
        let (tx, rx) = unbounded_channel();
        qs.insert(name.to_string(), tx.clone());
        let (cfg, b, me, name) = (self.cfg.clone(), self.me.upgrade().unwrap(), tx.clone(), name.to_string());
        tokio::spawn(async move {
            let (rtx, _rrx) = tokio::sync::oneshot::channel();
            Queue::new(name, cfg, b).run(me, rx, rtx).await
        });
        tx
    }
}

fn valid_name(s: &[u8]) -> bool {
    !s.is_empty() && s.len() <= 200 && s[0] != b'.' && s.iter().all(|&c| c.is_ascii_alphanumeric() || c == b'.' || c == b'_' || c == b'-')
}

async fn writer(mut w: tokio::net::tcp::OwnedWriteHalf, mut out: UnboundedReceiver<Bytes>) {
    let mut ok = true;
    let mut buf = BytesMut::new();
    while let Some(s) = out.recv().await {
        if s.is_empty() {
            return;
        }
        let mut stop = false;
        buf.extend_from_slice(&s);
        while let Ok(m) = out.try_recv() {
            if m.is_empty() {
                stop = true;
                break;
            }
            buf.extend_from_slice(&m);
        }
        if ok && w.write_all(&buf).await.is_err() {
            ok = false;
        }
        buf.clear();
        if stop {
            return;
        }
    }
}

fn now_ms() -> i64 {
    queue::now_ms()
}

async fn serve_conn(b: Arc<Broker>, c: TcpStream, conn: i64, ctl: UnboundedSender<i32>) {
    let (rd, wr) = c.into_split();
    let (out, orx): (Out, _) = unbounded_channel();
    let w = tokio::spawn(writer(wr, orx));
    let mut r = BufReader::with_capacity(64 * 1024, rd);
    let mut cache: HashMap<Vec<u8>, UnboundedSender<Cmd>> = HashMap::new();
    let mut subs: HashMap<i64, (UnboundedSender<Cmd>, i64)> = HashMap::new();
    let mut line = Vec::with_capacity(256);
    macro_rules! lookup {
        ($q:expr) => {{
            let q: &[u8] = $q;
            match cache.get(q) {
                Some(i) => i.clone(),
                None => {
                    let i = b.inbox(std::str::from_utf8(q).unwrap());
                    cache.insert(q.to_vec(), i.clone());
                    i
                }
            }
        }};
    }
    loop {
        line.clear();
        match r.read_until(b'\n', &mut line).await {
            Ok(n) if n >= 2 && line[n - 1] == b'\n' => {}
            _ => break,
        }
        let op = line[0];
        let mut pos = 1;
        match op {
            b'P' => {
                let id = read_int(&line, &mut pos);
                let q = read_word(&line, &mut pos).to_vec();
                let delay = read_int(&line, &mut pos);
                let n = read_int(&line, &mut pos);
                if id < 0 || delay < 0 || n < 0 || !valid_name(&q) {
                    let _ = out.send(Bytes::from(format!("E {id} bad publish\n")));
                    break;
                }
                let mut body = vec![0u8; n as usize];
                if r.read_exact(&mut body).await.is_err() {
                    break;
                }
                let at = if delay > 0 { now_ms() + delay } else { 0 };
                let crc = crc32fast::hash(&body);
                let _ = lookup!(&q).send(Cmd::Pub { conn, out: out.clone(), id, body: Bytes::from(body), crc, at });
            }
            b'B' => {
                let id = read_int(&line, &mut pos);
                let q = read_word(&line, &mut pos).to_vec();
                let delay = read_int(&line, &mut pos);
                let k = read_int(&line, &mut pos);
                if id < 0 || delay < 0 || k < 0 || !valid_name(&q) {
                    let _ = out.send(Bytes::from(format!("E {id} bad batch\n")));
                    break;
                }
                let mut lens = Vec::with_capacity(k as usize);
                let mut total = 0usize;
                let mut bad = false;
                for _ in 0..k {
                    let l = read_int(&line, &mut pos);
                    if l < 0 {
                        bad = true;
                        break;
                    }
                    lens.push(l as usize);
                    total += l as usize;
                }
                if bad {
                    let _ = out.send(Bytes::from(format!("E {id} bad batch\n")));
                    break;
                }
                let mut blob = vec![0u8; total];
                if r.read_exact(&mut blob).await.is_err() {
                    break;
                }
                let blob = Bytes::from(blob);
                let mut bodies = Vec::with_capacity(lens.len());
                let mut crcs = Vec::with_capacity(lens.len());
                let mut p = 0;
                for l in lens {
                    let s = blob.slice(p..p + l);
                    crcs.push(crc32fast::hash(&s));
                    bodies.push(s);
                    p += l;
                }
                let at = if delay > 0 { now_ms() + delay } else { 0 };
                let _ = lookup!(&q).send(Cmd::Batch { conn, out: out.clone(), id, bodies, crcs, at });
            }
            b'A' | b'N' => {
                let sid = read_int(&line, &mut pos);
                let mut seqs = Vec::new();
                loop {
                    let s = read_int(&line, &mut pos);
                    if s < 0 {
                        break;
                    }
                    seqs.push(s);
                }
                if let Some((inbox, cid)) = subs.get(&sid) {
                    let cid = *cid;
                    let _ = inbox.send(if op == b'A' { Cmd::Ack { cid, seqs } } else { Cmd::Nack { cid, seqs } });
                }
            }
            b'S' => {
                let sid = read_int(&line, &mut pos);
                let q = read_word(&line, &mut pos).to_vec();
                let g = read_word(&line, &mut pos).to_vec();
                let pf = read_int(&line, &mut pos);
                if sid < 0 || sid >= 100000 || pf < 0 || !valid_name(&q) || !valid_name(&g) || subs.contains_key(&sid) {
                    let _ = out.send(Bytes::from(format!("E {sid} bad subscribe\n")));
                    continue;
                }
                let inbox = lookup!(&q);
                let cid = conn * 100000 + sid;
                subs.insert(sid, (inbox.clone(), cid));
                let group = String::from_utf8(g).unwrap();
                let _ = inbox.send(Cmd::Sub { cid, sid, out: out.clone(), group, prefetch: pf as usize });
            }
            b'F' => {
                let sid = read_int(&line, &mut pos);
                let mx = read_int(&line, &mut pos);
                match subs.get(&sid) {
                    Some((inbox, cid)) if mx >= 0 => {
                        let _ = inbox.send(Cmd::Fetch { cid: *cid, max: mx as usize });
                    }
                    _ => {
                        let _ = out.send(Bytes::from(format!("F {sid} 0\n")));
                    }
                }
            }
            b'U' => {
                let sid = read_int(&line, &mut pos);
                if let Some((inbox, cid)) = subs.remove(&sid) {
                    let _ = inbox.send(Cmd::Unsub { cid });
                }
            }
            b'T' => {
                let id = read_int(&line, &mut pos);
                let q = std::str::from_utf8(read_word(&line, &mut pos)).unwrap_or("").to_string();
                let inbox = b.queues.lock().unwrap().get(&q).cloned();
                match inbox {
                    Some(i) => {
                        let _ = i.send(Cmd::Stats { out: out.clone(), id });
                    }
                    None => {
                        let _ = out.send(Bytes::from(format!("E {id} no such queue\n")));
                    }
                }
            }
            b'L' => {
                let id = read_int(&line, &mut pos);
                let mut names: Vec<String> = b.queues.lock().unwrap().keys().cloned().collect();
                names.sort();
                let txt = format!("[{}]", names.iter().map(|n| format!("{n:?}")).collect::<Vec<_>>().join(","));
                let _ = out.send(Bytes::from(format!("J {id} {}\n{txt}", txt.len())));
            }
            b'H' => {
                let id = read_int(&line, &mut pos);
                let _ = out.send(Bytes::from(format!("K {id}\n")));
            }
            b'X' => {
                let _ = ctl.send(1);
            }
            b'Q' => break,
            _ => {
                let _ = out.send(Bytes::from_static(b"E 0 unknown command\n"));
                break;
            }
        }
    }
    for (_, (inbox, cid)) in subs {
        let _ = inbox.send(Cmd::Unsub { cid });
    }
    let _ = out.send(Bytes::new());
    let _ = w.await;
}

fn main() {
    let mut cfg = Config {
        dir: "./rustq-data".into(), host: "0.0.0.0".into(), port: 7070, sync: 1, interval_ms: 10, full: false,
        segment_bytes: 64 << 20, visibility_ms: 30000, max_attempts: 5, ckpt_bytes: 32 << 20,
    };
    let args: Vec<String> = std::env::args().collect();
    let mut i = 1;
    while i < args.len() {
        let a = args[i].as_str();
        let v = args.get(i + 1).cloned().unwrap_or_default();
        match a {
            "--full" => {
                cfg.full = true;
                i += 1;
                continue;
            }
            "--host" => cfg.host = v,
            "--port" => cfg.port = v.parse().unwrap_or(7070),
            "--data" => cfg.dir = v,
            "--sync" => {
                cfg.sync = match v.as_str() {
                    "none" => 0,
                    "batch" => 1,
                    "interval" => 2,
                    _ => {
                        println!("--sync: none, batch, or interval");
                        std::process::exit(2)
                    }
                }
            }
            "--interval" => cfg.interval_ms = v.parse().unwrap_or(10),
            "--segment-mb" => cfg.segment_bytes = v.parse::<i64>().unwrap_or(64) << 20,
            "--visibility-ms" => cfg.visibility_ms = v.parse().unwrap_or(30000),
            "--max-attempts" => cfg.max_attempts = v.parse().unwrap_or(5),
            _ => {
                println!("unknown option {a}");
                std::process::exit(2)
            }
        }
        i += 2;
    }
    tokio::runtime::Builder::new_multi_thread().enable_all().build().unwrap().block_on(serve(Arc::new(cfg)));
}

async fn serve(cfg: Arc<Config>) {
    let t0 = std::time::Instant::now();
    let _ = std::fs::create_dir_all(&cfg.dir);
    let b = Arc::new_cyclic(|me| Broker { cfg: cfg.clone(), queues: Mutex::new(HashMap::new()), me: me.clone() });
    let mut readies = vec![];
    let mut names: Vec<String> = std::fs::read_dir(&cfg.dir)
        .map(|rd| rd.filter_map(|e| e.ok()).map(|e| e.file_name().to_string_lossy().into_owned()).collect())
        .unwrap_or_default();
    names.sort();
    for name in names {
        if !valid_name(name.as_bytes()) || std::fs::metadata(format!("{}/{name}/acks.log", cfg.dir)).is_err() {
            continue;
        }
        let (tx, rx) = unbounded_channel();
        b.queues.lock().unwrap().insert(name.clone(), tx.clone());
        let (rtx, rrx) = tokio::sync::oneshot::channel();
        readies.push(rrx);
        let (cfg, bb) = (cfg.clone(), b.clone());
        tokio::spawn(async move { Queue::new(name, cfg, bb).run(tx, rx, rtx).await });
    }
    let n = readies.len();
    let mut kept = 0;
    for r in readies {
        kept += r.await.unwrap_or(0);
    }
    if n > 0 {
        println!("rustq: recovered {n} queues ({kept} messages kept) in {} ms", t0.elapsed().as_millis());
    }
    let l = TcpListener::bind((cfg.host.as_str(), cfg.port)).await.unwrap_or_else(|e| log::fatal(&e.to_string()));
    println!("rustq: listening on port {}", l.local_addr().unwrap().port());
    let (ctl, mut ctl_rx) = unbounded_channel::<i32>();
    let ctl2 = ctl.clone();
    tokio::spawn(async move {
        let mut term = tokio::signal::unix::signal(tokio::signal::unix::SignalKind::terminate()).unwrap();
        tokio::select! {
            _ = tokio::signal::ctrl_c() => {}
            _ = term.recv() => {}
        }
        let _ = ctl2.send(1);
    });
    let bb = b.clone();
    let acceptor = tokio::spawn(async move {
        let mut conn = 0i64;
        loop {
            let Ok((c, _)) = l.accept().await else { continue };
            let _ = c.set_nodelay(true);
            conn += 1;
            tokio::spawn(serve_conn(bb.clone(), c, conn, ctl.clone()));
        }
    });
    ctl_rx.recv().await;
    println!("rustq: shutting down");
    acceptor.abort();
    let qs: Vec<UnboundedSender<Cmd>> = b.queues.lock().unwrap().values().cloned().collect();
    let (dtx, mut drx) = unbounded_channel();
    for q in &qs {
        let _ = q.send(Cmd::Shutdown { done: dtx.clone() });
    }
    for _ in 0..qs.len() {
        drx.recv().await;
    }
    println!("rustq: stopped ({} queues flushed)", qs.len());
    std::process::exit(0);
}
