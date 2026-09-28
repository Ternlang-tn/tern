// 100k tasks each sleep 10ms, then finish
use std::time::Duration;
#[tokio::main]
async fn main() {
    let mut hs = Vec::with_capacity(100_000);
    for _ in 0..100_000 {
        hs.push(tokio::spawn(async {
            tokio::time::sleep(Duration::from_millis(10)).await;
            1i64
        }));
    }
    let mut total = 0i64;
    for h in hs {
        total += h.await.unwrap();
    }
    println!("{}", total);
}
