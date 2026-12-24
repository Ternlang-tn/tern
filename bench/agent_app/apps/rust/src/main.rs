use std::env;
use std::net::SocketAddr;
use std::time::Duration;

use tokio::net::TcpListener;
use tokio::signal::unix::{SignalKind, signal};

#[tokio::main]
async fn main() {
    if let Err(e) = run().await {
        eprintln!("shortener: {e}");
        std::process::exit(1);
    }
}

async fn run() -> Result<(), Box<dyn std::error::Error>> {
    let var = |name: &str, default: &str| {
        env::var(name)
            .ok()
            .filter(|v| !v.is_empty())
            .unwrap_or_else(|| default.to_string())
    };
    let port: u16 = var("PORT", "8080")
        .parse()
        .map_err(|_| "PORT must be a number from 0 to 65535")?;
    let db_path = var("DB_PATH", "app.db");
    let secret = var("APP_SECRET", "");
    let secret = if secret.is_empty() {
        eprintln!("shortener: APP_SECRET not set; using the insecure development default");
        "dev-secret-change-me".to_string()
    } else {
        secret
    };

    let app = shortener::app(&db_path, secret.as_bytes())?;
    let listener = TcpListener::bind(SocketAddr::from(([0, 0, 0, 0], port))).await?;
    eprintln!(
        "shortener: listening on {}, db {db_path}",
        listener.local_addr()?
    );

    let mut term = signal(SignalKind::terminate())?;
    let mut int = signal(SignalKind::interrupt())?;
    let (stop_tx, stop_rx) = tokio::sync::oneshot::channel::<()>();
    let server = axum::serve(listener, app).with_graceful_shutdown(async move {
        let _ = stop_rx.await;
    });
    let mut server = std::pin::pin!(server.into_future());

    tokio::select! {
        r = &mut server => return Ok(r?),
        _ = term.recv() => {}
        _ = int.recv() => {}
    }
    let _ = stop_tx.send(());
    // Let requests in flight finish, but don't wait forever on a slow client.
    match tokio::time::timeout(Duration::from_secs(5), server).await {
        Ok(r) => Ok(r?),
        Err(_) => Ok(()),
    }
}
