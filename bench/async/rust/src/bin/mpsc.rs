// 8 producers send 1M messages each into one channel; one consumer sums them
// The body runs as a spawned task (on a worker thread), like main() in Tern and Go;
// code inside #[tokio::main]'s own future runs on the main thread, off the workers.
use tokio::sync::mpsc;
#[tokio::main]
async fn main() {
    let total = tokio::spawn(async {
        let (tx, mut rx) = mpsc::channel::<i64>(1024);
        for _ in 0..8 {
            let tx = tx.clone();
            tokio::spawn(async move {
                for i in 0..1_000_000i64 {
                    tx.send(i).await.unwrap();
                }
            });
        }
        drop(tx);
        let mut total = 0i64;
        while let Some(x) = rx.recv().await {
            total += x;
        }
        total
    }).await.unwrap();
    println!("{}", total);
}
