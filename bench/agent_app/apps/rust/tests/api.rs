use std::path::PathBuf;
use std::sync::atomic::{AtomicUsize, Ordering};

use reqwest::{Client, Method, Response, redirect::Policy};
use serde_json::{Value, json};

struct Server {
    base: String,
    http: Client,
    dir: PathBuf,
}

impl Drop for Server {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.dir);
    }
}

async fn serve(db: &str) -> String {
    let app = shortener::app(db, b"test-secret").unwrap();
    let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let base = format!("http://{}", listener.local_addr().unwrap());
    tokio::spawn(async move { axum::serve(listener, app).await.unwrap() });
    base
}

async fn start() -> Server {
    static N: AtomicUsize = AtomicUsize::new(0);
    let dir = std::env::temp_dir().join(format!(
        "shortener-test-{}-{}",
        std::process::id(),
        N.fetch_add(1, Ordering::Relaxed)
    ));
    std::fs::create_dir_all(&dir).unwrap();
    let base = serve(dir.join("t.db").to_str().unwrap()).await;
    let http = Client::builder().redirect(Policy::none()).build().unwrap();
    Server { base, http, dir }
}

impl Server {
    async fn send(
        &self,
        method: Method,
        path: &str,
        token: Option<&str>,
        body: Option<&str>,
    ) -> Response {
        let mut req = self.http.request(method, format!("{}{path}", self.base));
        if let Some(t) = token {
            req = req.bearer_auth(t);
        }
        if let Some(b) = body {
            req = req.body(b.to_string());
        }
        req.send().await.unwrap()
    }

    async fn call(
        &self,
        method: Method,
        path: &str,
        token: Option<&str>,
        body: Option<Value>,
    ) -> (u16, Value) {
        let body = body.map(|b| b.to_string());
        let res = self.send(method, path, token, body.as_deref()).await;
        let status = res.status().as_u16();
        let text = res.text().await.unwrap();
        (status, serde_json::from_str(&text).unwrap_or(Value::Null))
    }

    async fn login(&self, email: &str) -> String {
        let creds = json!({"email": email, "password": "password123"});
        let (status, _) = self
            .call(Method::POST, "/api/signup", None, Some(creds.clone()))
            .await;
        assert_eq!(status, 201);
        let (status, body) = self
            .call(Method::POST, "/api/login", None, Some(creds))
            .await;
        assert_eq!(status, 200);
        body["token"].as_str().unwrap().to_string()
    }

    async fn create(&self, token: &str, body: Value) -> (u16, Value) {
        self.call(Method::POST, "/api/links", Some(token), Some(body))
            .await
    }
}

#[tokio::test]
async fn health_and_unknown_routes() {
    let s = start().await;
    let res = s.send(Method::GET, "/healthz", None, None).await;
    assert_eq!(res.status(), 200);
    assert_eq!(res.text().await.unwrap(), "ok");
    for path in ["/nope-nothing", "/a/b/c", "/api/nothing/here", "/%FF"] {
        let (status, body) = s.call(Method::GET, path, None, None).await;
        assert_eq!(status, 404, "{path}");
        assert!(body["error"].is_string(), "{path}");
    }
    let (status, body) = s.call(Method::PUT, "/api/signup", None, None).await;
    assert_eq!(status, 405);
    assert!(body["error"].is_string());
}

#[tokio::test]
async fn signup_and_login() {
    let s = start().await;
    let post = |path: &'static str, body: Value| s.call(Method::POST, path, None, Some(body));

    let (status, body) = post("/api/signup", json!({"email": "nope", "password": "short"})).await;
    assert_eq!(status, 422);
    assert!(body["errors"]["email"].is_string());
    assert!(body["errors"]["password"].is_string());
    let (status, body) = post(
        "/api/signup",
        json!({"email": "a@localhost", "password": "password123"}),
    )
    .await;
    assert_eq!(status, 422);
    assert!(body["errors"].get("password").is_none());
    let (status, _) = post("/api/signup", json!({})).await;
    assert_eq!(status, 422);

    let (status, body) = post(
        "/api/signup",
        json!({"email": "Ann@Example.com", "password": "password123"}),
    )
    .await;
    assert_eq!(status, 201);
    assert!(body["id"].is_i64());
    let (status, _) = post(
        "/api/signup",
        json!({"email": "ann@example.COM", "password": "password456"}),
    )
    .await;
    assert_eq!(status, 409);

    let (status, body) = post(
        "/api/login",
        json!({"email": "ANN@example.com", "password": "password123"}),
    )
    .await;
    assert_eq!(status, 200);
    assert!(body["token"].is_string());
    for bad in [
        json!({"email": "ann@example.com", "password": "wrong-password"}),
        json!({"email": "bob@example.com", "password": "password123"}),
        json!({}),
    ] {
        assert_eq!(post("/api/login", bad).await.0, 401);
    }

    for path in ["/api/signup", "/api/login"] {
        for bad in ["{", "", "[1]"] {
            let res = s.send(Method::POST, path, None, Some(bad)).await;
            assert_eq!(res.status(), 400, "{path} {bad:?}");
        }
    }
    let huge = "x".repeat(100_000);
    let res = s.send(Method::POST, "/api/signup", None, Some(&huge)).await;
    assert_eq!(res.status(), 413);
}

#[tokio::test]
async fn links_require_a_token() {
    let s = start().await;
    for (method, path) in [
        (Method::GET, "/api/links"),
        (Method::POST, "/api/links"),
        (Method::GET, "/api/links/abc"),
        (Method::DELETE, "/api/links/abc"),
    ] {
        for token in [None, Some("garbage"), Some("1.9999999999.00")] {
            let (status, body) = s.call(method.clone(), path, token, None).await;
            assert_eq!(status, 401, "{method} {path}");
            assert!(body["error"].is_string());
        }
    }
}

#[tokio::test]
async fn link_lifecycle() {
    let s = start().await;
    let ann = s.login("ann@example.com").await;
    let bob = s.login("bob@example.com").await;

    let (status, body) = s
        .create(
            &ann,
            json!({"url": "https://example.com/a", "slug": "first"}),
        )
        .await;
    assert_eq!(status, 201);
    assert_eq!(
        body,
        json!({"slug": "first", "url": "https://example.com/a", "clicks": 0})
    );

    let (status, random) = s.create(&ann, json!({"url": "http://example.com/b"})).await;
    assert_eq!(status, 201);
    let slug = random["slug"].as_str().unwrap().to_string();
    assert_eq!(slug.len(), 7);
    assert!(
        slug.bytes()
            .all(|b| b.is_ascii_lowercase() || b.is_ascii_digit())
    );

    for taken in ["first", "healthz"] {
        let (status, _) = s
            .create(&bob, json!({"url": "https://example.com", "slug": taken}))
            .await;
        assert_eq!(status, 409, "{taken}");
    }
    let (status, body) = s
        .create(&ann, json!({"url": "ftp://x", "slug": "No"}))
        .await;
    assert_eq!(status, 422);
    assert!(body["errors"]["url"].is_string() && body["errors"]["slug"].is_string());
    for url in ["https://a.com/\r\nSet-Cookie: x", "example.com"] {
        assert_eq!(s.create(&ann, json!({"url": url})).await.0, 422);
    }
    for bad in ["ab", "a_b", "UPPER", &"a".repeat(33)] {
        let (status, _) = s
            .create(&ann, json!({"url": "https://example.com", "slug": bad}))
            .await;
        assert_eq!(status, 422, "{bad}");
    }
    let res = s
        .send(Method::POST, "/api/links", Some(&ann), Some("{oops"))
        .await;
    assert_eq!(res.status(), 400);

    // Redirect counts; HEAD does not.
    let res = s.send(Method::GET, "/first", None, None).await;
    assert_eq!(res.status(), 302);
    assert_eq!(res.headers()["location"], "https://example.com/a");
    assert_eq!(
        s.send(Method::HEAD, "/first", None, None).await.status(),
        302
    );

    let (status, body) = s.call(Method::GET, "/api/links", Some(&ann), None).await;
    assert_eq!(status, 200);
    assert_eq!(body[0]["slug"], slug.as_str());
    assert_eq!(
        body[1],
        json!({"slug": "first", "url": "https://example.com/a", "clicks": 1})
    );
    let (_, body) = s.call(Method::GET, "/api/links", Some(&bob), None).await;
    assert_eq!(body, json!([]));

    // Another user's link looks absent.
    for method in [Method::GET, Method::DELETE] {
        let (status, _) = s.call(method, "/api/links/first", Some(&bob), None).await;
        assert_eq!(status, 404);
    }
    let (status, body) = s
        .call(Method::GET, "/api/links/first", Some(&ann), None)
        .await;
    assert_eq!((status, &body["clicks"]), (200, &json!(1)));

    let (status, _) = s
        .call(Method::DELETE, "/api/links/first", Some(&ann), None)
        .await;
    assert_eq!(status, 204);
    let (status, _) = s
        .call(Method::DELETE, "/api/links/first", Some(&ann), None)
        .await;
    assert_eq!(status, 404);
    assert_eq!(
        s.send(Method::GET, "/first", None, None).await.status(),
        404
    );
}

#[tokio::test(flavor = "multi_thread", worker_threads = 4)]
async fn concurrent_clicks_are_counted_exactly_and_persist() {
    let s = start().await;
    let ann = s.login("ann@example.com").await;
    for slug in ["aaa", "bbb"] {
        let body = json!({"url": "https://example.com", "slug": slug});
        assert_eq!(s.create(&ann, body).await.0, 201);
    }

    let mut tasks = tokio::task::JoinSet::new();
    for worker in 0..50 {
        let (http, base) = (s.http.clone(), s.base.clone());
        tasks.spawn(async move {
            for i in 0..20 {
                let slug = if (worker + i) % 4 == 0 { "bbb" } else { "aaa" };
                let res = http.get(format!("{base}/{slug}")).send().await.unwrap();
                assert_eq!(res.status(), 302);
            }
        });
    }
    while let Some(r) = tasks.join_next().await {
        r.unwrap();
    }

    let clicks = |list: &Value| (list[1]["clicks"].clone(), list[0]["clicks"].clone());
    let (_, list) = s.call(Method::GET, "/api/links", Some(&ann), None).await;
    assert_eq!(clicks(&list), (json!(750), json!(250)));

    // A second server on the same file sees the committed data.
    let other = serve(s.dir.join("t.db").to_str().unwrap()).await;
    let list: Value = s
        .http
        .get(format!("{other}/api/links"))
        .bearer_auth(&ann)
        .send()
        .await
        .unwrap()
        .json()
        .await
        .unwrap();
    assert_eq!(clicks(&list), (json!(750), json!(250)));
}
