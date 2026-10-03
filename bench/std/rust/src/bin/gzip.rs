// gzip: the same work as bench/std/tern/gzip.tn, with flate2 (its default backend, miniz_oxide), encoders made per
// call (flate2's GzEncoder is consumed by finish).
use flate2::read::MultiGzDecoder;
use flate2::write::GzEncoder;
use flate2::Compression;
use std::io::{Read, Write};
use std::time::Instant;

fn logs() -> Vec<u8> {
    let levels = ["info", "info", "info", "warn", "error", "debug"];
    let msgs = ["user login", "order created", "payment declined", "cache miss", "request done", "retrying upstream"];
    let paths = ["/api/v1/users", "/api/v1/orders", "/healthz", "/api/v1/search", "/static/app.js"];
    let mut x: i64 = 7;
    let mut out = String::new();
    while out.len() < 40_000_000 {
        x = x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
        let v = ((x as u64) >> 33) as i64 & 0x7fffffff;
        out.push_str(&format!(
            "2026-10-02T12:{}:{}Z level={} msg=\"{}\" user_id={} ip=10.0.{}.{} latency_ms={} path={}\n",
            v % 60, (v / 60) % 60, levels[(v % 6) as usize], msgs[((v / 6) % 6) as usize], v % 100000,
            (v / 7) % 256, (v / 11) % 256, v % 900, paths[((v / 13) % 5) as usize]));
    }
    out.into_bytes()
}

fn gz(data: &[u8], level: u32) -> Vec<u8> {
    let mut e = GzEncoder::new(Vec::new(), Compression::new(level));
    e.write_all(data).unwrap();
    e.finish().unwrap()
}

fn main() {
    let data = logs();
    let runs = 3;
    for level in [1u32, 6] {
        let mut g = Vec::new();
        let mut best = f64::MAX;
        for _ in 0..runs {
            let t = Instant::now();
            g = gz(&data, level);
            best = best.min(t.elapsed().as_secs_f64());
        }
        println!("gzip{}_MBps {} {}", level, (data.len() as f64 / best / 1e6) as i64, g.len());
        if level == 6 {
            let mut best = f64::MAX;
            let mut n = 0;
            for _ in 0..runs {
                let t = Instant::now();
                let mut out = Vec::new();
                MultiGzDecoder::new(&g[..]).read_to_end(&mut out).unwrap();
                n = out.len();
                best = best.min(t.elapsed().as_secs_f64());
            }
            println!("gunzip_MBps {} {}", (data.len() as f64 / best / 1e6) as i64, n);
        }
    }
    let mut total = 0;
    let t = Instant::now();
    for i in 0..20000usize {
        let a = (i * 2048) % (data.len() - 2048);
        total += gz(&data[a..a + 2048], 6).len();
    }
    println!("small_ns {} {}", t.elapsed().as_nanos() / 20000, total);
}
