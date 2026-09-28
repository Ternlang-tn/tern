// The HTTPS server for the TLS server benchmark: axum + axum-server (rustls), tokio
// current_thread (one thread), "hello" at every path. `tlsserver PORT` (run in bench/std).
use axum::{routing::get, Router};
use axum_server::tls_rustls::RustlsConfig;

#[tokio::main(flavor = "current_thread")]
async fn main() {
    let port: u16 = std::env::args().nth(1).unwrap().parse().unwrap();
    // rustls' default provider (aws-lc-rs); both providers are compiled in because reqwest
    // brings ring, so pick one explicitly
    rustls::crypto::aws_lc_rs::default_provider().install_default().unwrap();
    let cfg = RustlsConfig::from_pem_file("cert.pem", "key.pem").await.unwrap();
    let app = Router::new().route("/", get(|| async { "hello" }));
    axum_server::bind_rustls(([127, 0, 0, 1], port).into(), cfg).serve(app.into_make_service()).await.unwrap();
}
