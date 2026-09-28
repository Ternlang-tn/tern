// 100k tasks all waiting at once (each sleeps 1s): the memory a waiting task costs
use std::time::Duration;
#[tokio::main]
async fn main() {
    let mut hs = Vec::with_capacity(100_000);
    for _ in 0..100_000 {
        hs.push(tokio::spawn(async {
            tokio::time::sleep(Duration::from_millis(1000)).await;
            1i64
        }));
    }
    let mut total = 0i64;
    for h in hs {
        total += h.await.unwrap();
    }
    println!("{}", total);
}
