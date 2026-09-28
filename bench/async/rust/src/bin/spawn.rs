// spawn 1M tasks, join them all
// (Spawning from #[tokio::main]'s own future, as here, measured faster than spawning from
// inside a worker task, so this one stays on the main thread; see pingpong.rs.)
#[tokio::main]
async fn main() {
    let n = 1_000_000;
    let mut hs = Vec::with_capacity(n);
    for i in 0..n as i64 {
        hs.push(tokio::spawn(async move { i % 7 }));
    }
    let mut total = 0i64;
    for h in hs {
        total += h.await.unwrap();
    }
    println!("{}", total);
}
