// TLS client benchmark (tokio current_thread, reqwest + rustls): new connection per request
// (handshake cost), sequential keep-alive requests, and 50 concurrent keep-alive clients.
use std::time::Instant;

#[tokio::main(flavor = "current_thread")]
async fn main() {
    let port = std::env::args().nth(1).unwrap();
    let url = format!("https://localhost:{}/", port);
    let ca = reqwest::Certificate::from_pem(&std::fs::read("../ca.pem").unwrap()).unwrap();
    let mk = |keep: bool| {
        let b = reqwest::Client::builder().add_root_certificate(ca.clone()).http1_only();
        if keep { b.pool_max_idle_per_host(100) } else { b.pool_max_idle_per_host(0) }.build().unwrap()
    };
    async fn get(c: &reqwest::Client, url: &str) -> usize {
        let r = c.get(url).send().await.unwrap();
        assert!(r.status() == 200);
        r.bytes().await.unwrap().len()
    }
    let c = mk(false);
    let t = Instant::now();
    for _ in 0..500 {
        get(&c, &url).await;
    }
    println!("handshake_rps {}", (500.0 / t.elapsed().as_secs_f64()) as i64);
    let c = mk(true);
    let t = Instant::now();
    for _ in 0..20000 {
        get(&c, &url).await;
    }
    println!("keepalive_rps {}", (20000.0 / t.elapsed().as_secs_f64()) as i64);
    let t = Instant::now();
    let mut hs = Vec::new();
    for _ in 0..50 {
        let c = c.clone();
        let url = url.clone();
        hs.push(tokio::task::spawn(async move {
            let mut n = 0;
            for _ in 0..400 {
                n += get(&c, &url).await;
            }
            n
        }));
    }
    for h in hs {
        h.await.unwrap();
    }
    println!("concurrent50_rps {}", (20000.0 / t.elapsed().as_secs_f64()) as i64);
}
