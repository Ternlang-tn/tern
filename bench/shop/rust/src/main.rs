// shop in Rust: the same service as examples/shop (Tern), for the comparison in
// bench/shop/results.md. axum + tokio-postgres/deadpool + redis-rs (ConnectionManager,
// multiplexed) + jsonwebtoken + argon2 + metrics-exporter-prometheus + tracing.
use argon2::password_hash::{rand_core::OsRng, PasswordHash, PasswordHasher, PasswordVerifier, SaltString};
use argon2::{Algorithm, Argon2, Params, Version};
use axum::extract::{ConnectInfo, MatchedPath, Path, Query, Request, State};
use axum::http::{HeaderMap, StatusCode};
use axum::middleware::{self, Next};
use axum::response::{IntoResponse, Response};
use axum::routing::{get, post};
use axum::{Json, Router};
use deadpool_postgres::{Manager, ManagerConfig, Pool, RecyclingMethod};
use jsonwebtoken::{decode, encode, DecodingKey, EncodingKey, Header, Validation};
use metrics_exporter_prometheus::{PrometheusBuilder, PrometheusHandle};
use redis::AsyncCommands;
use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;
use std::net::SocketAddr;
use std::sync::Arc;
use std::time::Instant;
use tokio_postgres::NoTls;
use tower_http::services::ServeDir;

#[derive(Clone)]
struct App {
    db: Pool,
    cache: redis::aio::ConnectionManager,
    secret: Arc<Vec<u8>>,
    prom: PrometheusHandle,
}

#[derive(Serialize)]
struct Product { id: i32, name: String, description: String, price_cents: i32, stock: i32 }
#[derive(Serialize)]
struct Order { id: i32, product_id: i32, qty: i32, total_cents: i32, created_at: String }
#[derive(Deserialize)]
struct SignupReq { email: String, name: String, password: String }
#[derive(Deserialize)]
struct LoginReq { email: String, password: String }
#[derive(Deserialize)]
struct OrderReq { product_id: i64, qty: i64 }
#[derive(Serialize, Deserialize)]
struct Claims { sub: String, iat: u64, exp: u64 }
#[derive(Deserialize)]
struct PageQ { page: Option<String> }

fn env(k: &str, d: &str) -> String { std::env::var(k).unwrap_or_else(|_| d.to_string()) }

fn argon() -> Argon2<'static> {
    Argon2::new(Algorithm::Argon2id, Version::V0x13, Params::new(19456, 2, 1, Some(32)).unwrap())
}

fn err_json(status: u16, msg: &str) -> Response {
    (StatusCode::from_u16(status).unwrap(), Json(serde_json::json!({ "error": msg }))).into_response()
}
fn json_raw(status: u16, body: String) -> Response {
    (StatusCode::from_u16(status).unwrap(), [("content-type", "application/json")], body).into_response()
}

// the same validation rules and messages as the Tern version
#[derive(Default)]
struct Check(BTreeMap<&'static str, String>);
impl Check {
    fn fail(&mut self, f: &'static str, m: String) { self.0.entry(f).or_insert(m); }
    fn email(&mut self, f: &'static str, v: &str) {
        let at = v.find('@');
        let dom = at.filter(|&i| i > 0).map(|i| &v[i + 1..]).unwrap_or("");
        let bad = at.map_or(true, |i| i == 0) || dom.contains('@') || dom.find('.').map_or(true, |i| i == 0) || dom.ends_with('.') || v.contains(' ');
        if bad { self.fail(f, "must be an email address".into()); }
    }
    fn problems(self) -> Response { (StatusCode::UNPROCESSABLE_ENTITY, Json(serde_json::json!({ "errors": self.0 }))).into_response() }
}

async fn signup(State(a): State<App>, body: axum::body::Bytes) -> Response {
    let Ok(s) = serde_json::from_slice::<SignupReq>(&body) else { return err_json(400, "expected a JSON body") };
    let mut c = Check::default();
    c.email("email", &s.email);
    if s.email.len() > 200 { c.fail("email", "must be at most 200 characters".into()); }
    if s.name.trim().is_empty() { c.fail("name", "is required".into()); }
    if s.name.len() > 100 { c.fail("name", "must be at most 100 characters".into()); }
    if s.password.len() < 8 { c.fail("password", "must be at least 8 characters".into()); }
    if s.password.len() > 200 { c.fail("password", "must be at most 200 characters".into()); }
    if !c.0.is_empty() { return c.problems(); }
    let pw = s.password.clone();
    let hash = tokio::task::spawn_blocking(move || {
        argon().hash_password(pw.as_bytes(), &SaltString::generate(&mut OsRng)).unwrap().to_string()
    }).await.unwrap();
    let db = a.db.get().await.unwrap();
    let st = db.prepare_cached("INSERT INTO users (email, name, password_hash) VALUES ($1, $2, $3) ON CONFLICT (email) DO NOTHING RETURNING id").await.unwrap();
    match db.query_opt(&st, &[&s.email.to_lowercase(), &s.name, &hash]).await {
        Ok(Some(row)) => json_raw(201, format!("{{\"id\":{}}}", row.get::<_, i32>(0))),
        Ok(None) => err_json(409, "that email is taken"),
        Err(_) => err_json(500, "database error"),
    }
}

async fn login(State(mut a): State<App>, ConnectInfo(addr): ConnectInfo<SocketAddr>, body: axum::body::Bytes) -> Response {
    let Ok(l) = serde_json::from_slice::<LoginReq>(&body) else { return err_json(400, "expected a JSON body") };
    let email = l.email.to_lowercase();
    let key = format!("shop:login:{}:{}", addr.ip(), email);
    let (n,): (i64,) = redis::pipe().incr(&key, 1).cmd("EXPIRE").arg(&key).arg(60).arg("NX").ignore()
        .query_async(&mut a.cache).await.unwrap_or((0,));
    if n > 10 {
        let mut r = err_json(429, "too many login attempts, try again in a minute");
        r.headers_mut().insert("retry-after", "60".parse().unwrap());
        return r;
    }
    let db = a.db.get().await.unwrap();
    let st = db.prepare_cached("SELECT id, password_hash FROM users WHERE email = $1").await.unwrap();
    let Ok(Some(row)) = db.query_opt(&st, &[&email]).await else { return err_json(401, "wrong email or password") };
    let (id, hash): (i32, String) = (row.get(0), row.get(1));
    let pw = l.password;
    let ok = tokio::task::spawn_blocking(move || {
        PasswordHash::new(&hash).map(|h| argon().verify_password(pw.as_bytes(), &h).is_ok()).unwrap_or(false)
    }).await.unwrap();
    if !ok { return err_json(401, "wrong email or password"); }
    let now = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).unwrap().as_secs();
    let tok = encode(&Header::default(), &Claims { sub: id.to_string(), iat: now, exp: now + 86400 }, &EncodingKey::from_secret(&a.secret)).unwrap();
    Json(serde_json::json!({ "token": tok })).into_response()
}

fn row_product(r: &tokio_postgres::Row) -> Product {
    Product { id: r.get(0), name: r.get(1), description: r.get(2), price_cents: r.get(3), stock: r.get(4) }
}

async fn list_products(State(mut a): State<App>, Query(q): Query<PageQ>) -> Response {
    let page = q.page.and_then(|p| p.parse::<i64>().ok()).filter(|&p| p >= 1).unwrap_or(1).min(100000);
    let key = format!("shop:products:{}", page);
    if let Ok(Some(s)) = a.cache.get::<_, Option<String>>(&key).await { return json_raw(200, s); }
    let db = a.db.get().await.unwrap();
    let st = db.prepare_cached("SELECT id, name, description, price_cents, stock FROM products ORDER BY id LIMIT 20 OFFSET $1").await.unwrap();
    let Ok(rows) = db.query(&st, &[&((page - 1) * 20)]).await else { return err_json(500, "database error") };
    let body = serde_json::to_string(&rows.iter().map(row_product).collect::<Vec<_>>()).unwrap();
    let _: Result<(), _> = a.cache.set_ex(&key, &body, 10).await;
    json_raw(200, body)
}

async fn get_product(State(mut a): State<App>, Path(id): Path<String>) -> Response {
    let id: i32 = id.parse().unwrap_or(0);
    let key = format!("shop:product:{}", id);
    if let Ok(Some(s)) = a.cache.get::<_, Option<String>>(&key).await { return json_raw(200, s); }
    let db = a.db.get().await.unwrap();
    let st = db.prepare_cached("SELECT id, name, description, price_cents, stock FROM products WHERE id = $1").await.unwrap();
    let Ok(Some(row)) = db.query_opt(&st, &[&id]).await else { return err_json(404, "no such product") };
    let body = serde_json::to_string(&row_product(&row)).unwrap();
    let _: Result<(), _> = a.cache.set_ex(&key, &body, 30).await;
    json_raw(200, body)
}

fn user(a: &App, h: &HeaderMap) -> Option<String> {
    let v = h.get("authorization")?.to_str().ok()?;
    let t = v.strip_prefix("Bearer ")?.trim();
    decode::<Claims>(t, &DecodingKey::from_secret(&a.secret), &Validation::default()).ok().map(|d| d.claims.sub)
}
fn unauthorized() -> Response { (StatusCode::UNAUTHORIZED, [("www-authenticate", "Bearer")], "unauthorized").into_response() }

async fn create_order(State(mut a): State<App>, h: HeaderMap, body: axum::body::Bytes) -> Response {
    let Some(user) = user(&a, &h) else { return unauthorized() };
    let Ok(o) = serde_json::from_slice::<OrderReq>(&body) else { return err_json(400, "expected a JSON body") };
    let mut c = Check::default();
    if o.product_id < 1 || o.product_id > 2000000000 { c.fail("product_id", "must be between 1 and 2000000000".into()); }
    if o.qty < 1 || o.qty > 10 { c.fail("qty", "must be between 1 and 10".into()); }
    if !c.0.is_empty() { return c.problems(); }
    let (pid, qty, uid) = (o.product_id as i32, o.qty as i32, user.parse::<i32>().unwrap_or(0));
    let mut db = a.db.get().await.unwrap();
    let tx = db.transaction().await.unwrap();
    let up = tx.prepare_cached("UPDATE products SET stock = stock - $1 WHERE id = $2 AND stock >= $1 RETURNING price_cents").await.unwrap();
    let Ok(Some(row)) = tx.query_opt(&up, &[&qty, &pid]).await else { return err_json(409, "not enough stock (or no such product)") };
    let price: i32 = row.get(0);
    let ins = tx.prepare_cached("INSERT INTO orders (user_id, product_id, qty, total_cents) VALUES ($1, $2, $3, $4) RETURNING id, product_id, qty, total_cents, created_at::text").await.unwrap();
    let Ok(r) = tx.query_one(&ins, &[&uid, &pid, &qty, &(qty * price)]).await else { return err_json(500, "database error") };
    let ord = Order { id: r.get(0), product_id: r.get(1), qty: r.get(2), total_cents: r.get(3), created_at: r.get(4) };
    if tx.commit().await.is_err() { return err_json(500, "database error"); }
    let _: Result<(), _> = a.cache.del(format!("shop:product:{}", pid)).await;
    (StatusCode::CREATED, Json(ord)).into_response()
}

async fn list_orders(State(a): State<App>, h: HeaderMap) -> Response {
    let Some(user) = user(&a, &h) else { return unauthorized() };
    let uid = user.parse::<i32>().unwrap_or(0);
    let db = a.db.get().await.unwrap();
    let st = db.prepare_cached("SELECT id, product_id, qty, total_cents, created_at::text FROM orders WHERE user_id = $1 ORDER BY id DESC LIMIT 20").await.unwrap();
    let Ok(rows) = db.query(&st, &[&uid]).await else { return err_json(500, "database error") };
    let os: Vec<Order> = rows.iter().map(|r| Order { id: r.get(0), product_id: r.get(1), qty: r.get(2), total_cents: r.get(3), created_at: r.get(4) }).collect();
    Json(os).into_response()
}

// metrics by route pattern, method and status, and one access-log line per request
async fn observe(ConnectInfo(addr): ConnectInfo<SocketAddr>, req: Request, next: Next) -> Response {
    let start = Instant::now();
    let route = req.extensions().get::<MatchedPath>().map(|m| m.as_str().to_string()).unwrap_or_default();
    let (method, path) = (req.method().to_string(), req.uri().path().to_string());
    let res = next.run(req).await;
    let secs = start.elapsed().as_secs_f64();
    let status = res.status().as_u16().to_string();
    let labels = [("route", route), ("method", method.clone()), ("status", status.clone())];
    metrics::counter!("http_requests_total", &labels).increment(1);
    metrics::histogram!("http_request_duration_seconds", &labels).record(secs);
    tracing::info!(method = %method, path = %path, status = %status, ms = secs * 1000.0, ip = %addr.ip(), "request");
    res
}

async fn migrate(db: &Pool) {
    let c = db.get().await.unwrap();
    for s in [
        "CREATE TABLE IF NOT EXISTS users (id serial PRIMARY KEY, email text UNIQUE NOT NULL, name text NOT NULL, password_hash text NOT NULL, created_at timestamptz NOT NULL DEFAULT now())",
        "CREATE TABLE IF NOT EXISTS products (id serial PRIMARY KEY, name text NOT NULL, description text NOT NULL, price_cents int NOT NULL, stock int NOT NULL)",
        "CREATE TABLE IF NOT EXISTS orders (id serial PRIMARY KEY, user_id int NOT NULL REFERENCES users(id), product_id int NOT NULL REFERENCES products(id), qty int NOT NULL, total_cents int NOT NULL, created_at timestamptz NOT NULL DEFAULT now())",
        "CREATE INDEX IF NOT EXISTS orders_user ON orders (user_id, id DESC)",
    ] { c.batch_execute(s).await.unwrap(); }
    let n: i64 = c.query_one("SELECT count(*) FROM products", &[]).await.unwrap().get(0);
    if n == 0 {
        c.batch_execute("INSERT INTO products (name, description, price_cents, stock) SELECT 'Product ' || i, 'A fine product, number ' || i, 100 + (i * 37) % 9900, 1000000 FROM generate_series(1, 1000) i").await.unwrap();
    }
}

fn main() {
    let threads: usize = env("SHOP_THREADS", "4").parse().unwrap_or(4);
    let blocking: usize = env("SHOP_BLOCKING_THREADS", "512").parse().unwrap_or(512);
    tokio::runtime::Builder::new_multi_thread().worker_threads(threads).max_blocking_threads(blocking)
        .enable_all().build().unwrap().block_on(run());
}

async fn run() {
    let level = if env("SHOP_LOG_LEVEL", "info") == "warn" { "warn" } else { "info" };
    tracing_subscriber::fmt().with_writer(std::io::stderr).with_env_filter(level).init();
    let cfg: tokio_postgres::Config = env("SHOP_DB", "postgres://postgres:tern@127.0.0.1:55432/postgres").parse().unwrap();
    let mgr = Manager::from_config(cfg, NoTls, ManagerConfig { recycling_method: RecyclingMethod::Fast });
    let db = Pool::builder(mgr).max_size(env("SHOP_DB_POOL", "16").parse().unwrap()).build().unwrap();
    migrate(&db).await;
    let cache = redis::Client::open(env("SHOP_REDIS", "redis://127.0.0.1:56379/3")).unwrap().get_connection_manager().await.unwrap();
    let prom = PrometheusBuilder::new().install_recorder().unwrap();
    let app = App { db, cache, secret: Arc::new(env("SHOP_SECRET", "dev-only-secret-change-me").into_bytes()), prom };
    let router = Router::new()
        .route("/healthz", get(|| async { "ok" }))
        .route("/api/signup", post(signup))
        .route("/api/login", post(login))
        .route("/api/products", get(list_products))
        .route("/api/products/{id}", get(get_product))
        .route("/api/orders", post(create_order).get(list_orders))
        .route("/metrics", get(|State(a): State<App>| async move { a.prom.render() }))
        .fallback_service(ServeDir::new(env("SHOP_PUBLIC", "public")))
        .layer(middleware::from_fn(observe))
        .with_state(app);
    let port = env("SHOP_PORT", "8080");
    let listener = tokio::net::TcpListener::bind(format!("0.0.0.0:{}", port)).await.unwrap();
    tracing::info!(port = %port, "starting");
    axum::serve(listener, router.into_make_service_with_connect_info::<SocketAddr>())
        .with_graceful_shutdown(async {
            let mut term = tokio::signal::unix::signal(tokio::signal::unix::SignalKind::terminate()).unwrap();
            tokio::select! { _ = tokio::signal::ctrl_c() => {}, _ = term.recv() => {} }
        })
        .await.unwrap();
    tracing::info!("stopped");
}
