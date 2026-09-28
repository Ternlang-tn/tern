// bench/web2: the benchmark app in Rust (axum 0.8 + tokio), written the idiomatic way.
use axum::{
    extract::{ws::{Message, WebSocket, WebSocketUpgrade}, Path, Query, Request, State},
    http::StatusCode,
    middleware::{self, Next},
    response::{sse::{Event, Sse}, IntoResponse, Response},
    routing::{get, post},
    Json, Router,
};
use futures_util::stream::Stream;
use serde::{Deserialize, Serialize};
use std::{collections::HashMap, convert::Infallible, sync::Arc, time::Instant};
use tokio::sync::broadcast;
use tokio_stream::{wrappers::BroadcastStream, StreamExt};
use tower::ServiceBuilder;
use tower_http::{
    cors::CorsLayer,
    request_id::{MakeRequestUuid, PropagateRequestIdLayer, SetRequestIdLayer},
};

#[derive(Serialize, Deserialize, Clone)]
struct User { id: i64, name: String, email: String, tags: Vec<String> }

#[derive(Serialize)]
struct Message2 { message: &'static str }

#[derive(Clone)]
struct AppState { users: Arc<HashMap<i64, User>>, hub: broadcast::Sender<String> }

async fn plaintext() -> &'static str { "Hello, World!" }
async fn json() -> Json<Message2> { Json(Message2 { message: "Hello, World!" }) }
async fn user(Path(id): Path<i64>, State(st): State<AppState>) -> Response {
    match st.users.get(&id) {
        Some(u) => Json(u.clone()).into_response(),
        None => StatusCode::NOT_FOUND.into_response(),
    }
}
async fn echo(Json(u): Json<User>) -> Json<User> { Json(u) }

async fn ws(upgrade: WebSocketUpgrade) -> Response {
    upgrade.on_upgrade(|mut socket: WebSocket| async move {
        while let Some(Ok(msg)) = socket.recv().await {
            match msg {
                Message::Text(t) => { if socket.send(Message::Text(t)).await.is_err() { break; } }
                Message::Binary(b) => { if socket.send(Message::Binary(b)).await.is_err() { break; } }
                Message::Close(_) => break,
                _ => {}
            }
        }
    })
}

async fn sse(State(st): State<AppState>) -> Sse<impl Stream<Item = Result<Event, Infallible>>> {
    let rx = st.hub.subscribe();
    let stream = BroadcastStream::new(rx).filter_map(|m| m.ok().map(|s| Ok(Event::default().data(s))));
    Sse::new(stream)
}

#[derive(Deserialize)]
struct N { n: usize }
async fn publish(State(st): State<AppState>, Query(q): Query<N>) -> String {
    let mut subs = 0;
    for i in 0..q.n { subs = st.hub.send(format!("message {i}")).unwrap_or(0); }
    subs.to_string()
}

async fn log_requests(req: Request, next: Next) -> Response {
    let (method, path) = (req.method().clone(), req.uri().path().to_owned());
    let t0 = Instant::now();
    let res = next.run(req).await;
    tracing::info!("{} {} {} {:?}", method, path, res.status().as_u16(), t0.elapsed());
    res
}

fn main() {
    let threads: usize = std::env::var("THREADS").ok().and_then(|s| s.parse().ok()).unwrap_or(8);
    let port: u16 = std::env::var("PORT").ok().and_then(|s| s.parse().ok()).unwrap_or(8094);
    let (writer, _guard) = tracing_appender::non_blocking(std::io::stderr());
    tracing_subscriber::fmt().with_writer(writer).with_target(false).init();
    let mut users = HashMap::new();
    for i in 0..1000i64 {
        users.insert(i, User { id: i, name: format!("user {i}"), email: format!("user{i}@example.com"),
                               tags: vec!["member".into(), format!("group{}", i % 10)] });
    }
    let (hub, _) = broadcast::channel(1 << 16);
    let st = AppState { users: Arc::new(users), hub };
    let mw = Router::new().route("/mw/plaintext", get(plaintext)).layer(
        ServiceBuilder::new()
            .layer(SetRequestIdLayer::x_request_id(MakeRequestUuid))
            .layer(PropagateRequestIdLayer::x_request_id())
            .layer(CorsLayer::permissive())
            .layer(middleware::from_fn(log_requests)),
    );
    let app = Router::new()
        .route("/plaintext", get(plaintext))
        .route("/json", get(json))
        .route("/users/{id}", get(user))
        .route("/echo", post(echo))
        .route("/ws", get(ws))
        .route("/sse", get(sse))
        .route("/publish", post(publish))
        .merge(mw)
        .with_state(st);
    tokio::runtime::Builder::new_multi_thread().worker_threads(threads).enable_all().build().unwrap()
        .block_on(async {
            let listener = tokio::net::TcpListener::bind(("0.0.0.0", port)).await.unwrap();
            axum::serve(listener, app).await.unwrap();
        });
}
