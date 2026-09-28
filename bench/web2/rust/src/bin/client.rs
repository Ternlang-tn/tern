// bench/web2: HTTP client throughput in Rust (reqwest + tokio): C tasks share one
// pooled client and send GETs to a fixed server for D seconds.
use std::time::{Duration, Instant};
fn main() {
    let threads: usize = std::env::var("THREADS").ok().and_then(|s| s.parse().ok()).unwrap_or(8);
    let url = std::env::args().nth(1).unwrap_or("http://127.0.0.1:8092/plaintext".into());
    let conc: usize = std::env::args().nth(2).and_then(|s| s.parse().ok()).unwrap_or(64);
    let secs: u64 = std::env::args().nth(3).and_then(|s| s.parse().ok()).unwrap_or(5);
    tokio::runtime::Builder::new_multi_thread().worker_threads(threads).enable_all().build().unwrap().block_on(async move {
        let client = reqwest::Client::builder().pool_max_idle_per_host(conc).build().unwrap();
        let t0 = Instant::now();
        let deadline = t0 + Duration::from_secs(secs);
        let mut hs = Vec::new();
        for _ in 0..conc {
            let (client, url) = (client.clone(), url.clone());
            hs.push(tokio::spawn(async move {
                let mut n = 0u64;
                while Instant::now() < deadline {
                    let r = client.get(&url).send().await.unwrap();
                    let b = r.bytes().await.unwrap();
                    if b.len() == 13 { n += 1; }
                }
                n
            }));
        }
        let mut total = 0;
        for h in hs { total += h.await.unwrap(); }
        println!("{:.0} req/s", total as f64 / t0.elapsed().as_secs_f64());
    });
}
