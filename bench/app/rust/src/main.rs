// TechEmpower-style app: JSON serialization, one random DB row, N random DB rows.
use axum::{extract::Query, routing::get, Json, Router};
use rand::Rng;
use rusqlite::Connection;
use serde::{Deserialize, Serialize};
use std::cell::RefCell;

#[derive(Serialize)]
struct Message { message: &'static str }

#[derive(Serialize)]
struct World { id: i64, #[serde(rename = "randomNumber")] random_number: i64 }

#[derive(Deserialize)]
struct Params { n: Option<String> }

thread_local! {
    // one connection per worker thread, statements cached per connection
    static CONN: RefCell<Connection> = RefCell::new({
        let c = Connection::open("world.db").unwrap();
        c.pragma_update(None, "journal_mode", "WAL").unwrap();
        c
    });
}

fn fetch(id: i64) -> World {
    CONN.with(|c| {
        let c = c.borrow();
        let mut st = c.prepare_cached("SELECT id, randomNumber FROM world WHERE id = ?").unwrap();
        st.query_row([id], |r| Ok(World { id: r.get(0)?, random_number: r.get(1)? })).unwrap()
    })
}

async fn json() -> Json<Message> { Json(Message { message: "Hello, World!" }) }
async fn db() -> Json<World> { Json(fetch(rand::rng().random_range(1..=10000))) }
async fn queries(Query(p): Query<Params>) -> Json<Vec<World>> {
    let n = p.n.and_then(|s| s.parse::<i64>().ok()).unwrap_or(1).clamp(1, 500);
    // TX=1: wrap the reads in one transaction by hand (what Tern does automatically)
    let tx = std::env::var("TX").is_ok();
    if tx { CONN.with(|c| c.borrow().execute_batch("BEGIN").unwrap()); }
    let out = (0..n).map(|_| fetch(rand::rng().random_range(1..=10000))).collect();
    if tx { CONN.with(|c| c.borrow().execute_batch("COMMIT").unwrap()); }
    Json(out)
}

fn main() {
    let threads: usize = std::env::var("THREADS").ok().and_then(|s| s.parse().ok()).unwrap_or(8);
    let app = Router::new().route("/json", get(json)).route("/db", get(db)).route("/queries", get(queries));
    tokio::runtime::Builder::new_multi_thread().worker_threads(threads).enable_all().build().unwrap()
        .block_on(async {
            let port = std::env::var("PORT").unwrap_or("8095".into());
            let listener = tokio::net::TcpListener::bind(format!("0.0.0.0:{port}")).await.unwrap();
            axum::serve(listener, app).await.unwrap();
        });
}
