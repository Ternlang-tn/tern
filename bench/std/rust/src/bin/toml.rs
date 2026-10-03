// TOML: the same work as bench/std/tern/toml.tn, with the toml crate and serde.
use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;
use std::time::Instant;

#[derive(Serialize, Deserialize, Default)]
struct Package {
    name: String,
    version: String,
    source: String,
    checksum: String,
    #[serde(default)]
    dependencies: Vec<String>,
}

#[derive(Serialize, Deserialize, Default)]
struct Lock {
    version: i64,
    package: Vec<Package>,
}

#[derive(Deserialize)]
struct Tls { cert: String, key: String }
#[derive(Deserialize)]
struct Server { host: String, port: i64, timeout: f64, tls: Tls }
#[derive(Deserialize)]
struct Database { url: String, pool: i64, replicas: Vec<String> }
#[derive(Deserialize)]
struct Route { path: String, methods: Vec<String>, limit: i64 }
#[derive(Deserialize)]
#[allow(dead_code)]
struct Config {
    title: String,
    started: toml::value::Datetime,
    server: Server,
    database: Database,
    route: Vec<Route>,
    features: BTreeMap<String, bool>,
}

fn lockfile() -> String {
    let words = ["serde", "tokio", "core", "util", "derive", "sys", "macros", "impl"];
    let hex = b"0123456789abcdef";
    let mut x: i64 = 77;
    let mut next = || {
        x = x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
        ((x as u64) >> 33) as i64 & 0x7fffffff
    };
    let mut s = String::from("version = 4\n\n");
    for i in 0..40000i64 {
        let v = next();
        s.push_str(&format!("[[package]]\nname = \"pkg{}-{}\"\n", i, words[(v % 8) as usize]));
        s.push_str(&format!("version = \"{}.{}.{}\"\n", v % 10, (v / 10) % 20, (v / 200) % 30));
        s.push_str("source = \"registry+https://github.com/rust-lang/crates.io-index\"\nchecksum = \"");
        for _ in 0..64 {
            s.push(hex[(next() % 16) as usize] as char);
        }
        s.push_str("\"\n");
        let nd = v % 5;
        if nd > 0 {
            s.push_str("dependencies = [\n");
            for _ in 0..nd {
                let w = next();
                s.push_str(&format!(" \"pkg{}", w % (i + 1)));
                if w % 3 == 0 {
                    s.push_str(&format!(" {}.0.0", w % 7));
                }
                s.push_str("\",\n");
            }
            s.push_str("]\n");
        }
        s.push('\n');
    }
    s
}

fn config() -> String {
    let mut s = String::from("title = \"service\"\nstarted = 2026-10-03T08:00:00Z\n\n[server]\nhost = \"0.0.0.0\"\nport = 8_080\ntimeout = 30.5\ntls = { cert = \"/etc/tls/cert.pem\", key = \"/etc/tls/key.pem\" }\n\n");
    s.push_str("[database]\nurl = \"postgres://app:secret@db.internal:5432/app?sslmode=require\"\npool = 16\nreplicas = [\"db1.internal:5432\", \"db2.internal:5432\", \"db3.internal:5432\"]\n\n");
    for i in 0..8 {
        s.push_str(&format!("[[route]]\npath = \"/api/v1/resource{}/{{id}}\"\nmethods = [\"GET\", \"POST\", \"DELETE\"]\nlimit = {}\n\n", i, 100 * (i + 1)));
    }
    s.push_str("[features]\n");
    for i in 0..12 {
        s.push_str(&format!("flag_{} = {}\n", i, if i % 2 == 0 { "true" } else { "false" }));
    }
    s
}

fn mbps(bytes: usize, secs: f64) -> i64 {
    (bytes as f64 / secs / 1e6) as i64
}

fn main() {
    let text = lockfile();
    println!("bytes {}", text.len());
    let runs = 5;
    let mut best = f64::MAX;
    let mut sum = 0usize;
    for _ in 0..runs {
        let t = Instant::now();
        let v: toml::Table = toml::from_str(&text).unwrap();
        best = best.min(t.elapsed().as_secs_f64());
        sum += v["package"].as_array().unwrap().len();
    }
    println!("parse_MBps {} {}", mbps(text.len(), best), sum);
    best = f64::MAX;
    sum = 0;
    let mut lock = Lock::default();
    for _ in 0..runs {
        let t = Instant::now();
        let l: Lock = toml::from_str(&text).unwrap();
        best = best.min(t.elapsed().as_secs_f64());
        sum += l.package.len();
        for p in &l.package {
            sum += p.dependencies.len();
        }
        lock = l;
    }
    println!("decode_MBps {} {}", mbps(text.len(), best), sum);
    best = f64::MAX;
    sum = 0;
    for _ in 0..runs {
        let t = Instant::now();
        let out = toml::to_string(&lock).unwrap();
        best = best.min(t.elapsed().as_secs_f64());
        sum += out.len();
    }
    println!("encode_MBps {} {}", mbps(text.len(), best), sum);
    let c = config();
    let n = 20000;
    let mut sum: i64 = 0;
    let t = Instant::now();
    for _ in 0..n {
        let cfg: Config = toml::from_str(&c).unwrap();
        sum += cfg.server.port + cfg.route.len() as i64 + cfg.features.len() as i64;
        let _ = (&cfg.server.host, cfg.server.timeout, &cfg.server.tls.cert, &cfg.server.tls.key, &cfg.database.url, cfg.database.pool, cfg.database.replicas.len(), &cfg.title);
        for r in &cfg.route { let _ = (&r.path, r.methods.len(), r.limit); }
    }
    println!("config_ns {} {}", t.elapsed().as_nanos() / n as u128, sum);
}
