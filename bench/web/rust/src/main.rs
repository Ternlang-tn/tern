use axum::{extract::{Path, State}, http::StatusCode, response::IntoResponse, routing::get, Json, Router};
use serde::Serialize;
use std::{collections::HashMap, sync::Arc};

#[derive(Serialize, Clone)]
struct User { id: i64, name: String, email: String, tags: Vec<String> }

#[derive(Serialize)]
struct Message { message: &'static str }

async fn plaintext() -> &'static str { "Hello, World!" }
async fn json() -> Json<Message> { Json(Message { message: "Hello, World!" }) }
async fn user(Path(id): Path<i64>, State(users): State<Arc<HashMap<i64, User>>>) -> impl IntoResponse {
    match users.get(&id) {
        Some(u) => Json(u.clone()).into_response(),
        None => StatusCode::NOT_FOUND.into_response(),
    }
}

fn main() {
    let threads: usize = std::env::var("THREADS").ok().and_then(|s| s.parse().ok()).unwrap_or(8);
    let mut users = HashMap::new();
    for i in 0..1000i64 {
        users.insert(i, User { id: i, name: format!("user {i}"), email: format!("user{i}@example.com"),
                               tags: vec!["member".into(), format!("group{}", i % 10)] });
    }
    let app = Router::new()
        .route("/plaintext", get(plaintext))
        .route("/json", get(json))
        .route("/users/{id}", get(user))
        .with_state(Arc::new(users));
    tokio::runtime::Builder::new_multi_thread().worker_threads(threads).enable_all().build().unwrap()
        .block_on(async {
            let listener = tokio::net::TcpListener::bind("0.0.0.0:8092").await.unwrap();
            axum::serve(listener, app).await.unwrap();
        });
}
