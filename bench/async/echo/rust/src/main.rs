// TCP echo server: a tokio task per connection
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::TcpListener;

#[tokio::main]
async fn main() {
    let port = std::env::var("PORT").unwrap_or_else(|_| "9102".into());
    let l = TcpListener::bind(format!("0.0.0.0:{}", port)).await.unwrap();
    loop {
        let (mut c, _) = match l.accept().await {
            Ok(x) => x,
            Err(_) => continue,
        };
        let _ = c.set_nodelay(true);
        tokio::spawn(async move {
            let mut buf = vec![0u8; 65536];
            loop {
                let n = match c.read(&mut buf).await {
                    Ok(0) | Err(_) => break,
                    Ok(n) => n,
                };
                if c.write_all(&buf[..n]).await.is_err() {
                    break;
                }
            }
        });
    }
}
