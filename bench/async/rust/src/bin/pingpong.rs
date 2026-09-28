// two tasks bounce a counter 1M times over two channels
// The body runs as a spawned task (on a worker thread), like main() in Tern and Go;
// code inside #[tokio::main]'s own future runs on the main thread, off the workers.
use tokio::sync::mpsc;
#[tokio::main]
async fn main() {
    let x = tokio::spawn(async {
        let (atx, mut arx) = mpsc::channel::<i64>(1);
        let (btx, mut brx) = mpsc::channel::<i64>(1);
        tokio::spawn(async move {
            while let Some(x) = arx.recv().await {
                if btx.send(x + 1).await.is_err() { break; }
            }
        });
        let mut x = 0i64;
        for _ in 0..1_000_000 {
            atx.send(x).await.unwrap();
            x = brx.recv().await.unwrap();
        }
        x
    }).await.unwrap();
    println!("{}", x);
}
