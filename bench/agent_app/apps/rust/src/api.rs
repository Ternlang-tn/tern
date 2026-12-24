//! Routes and handlers.

use std::sync::Arc;

use axum::Router;
use axum::body::Bytes;
use axum::extract::rejection::{BytesRejection, PathRejection};
use axum::extract::{DefaultBodyLimit, FromRequestParts, Path, State};
use axum::http::request::Parts;
use axum::http::{HeaderValue, StatusCode, header};
use axum::response::{IntoResponse, Response};
use axum::routing::{get, post};
use rand::RngExt;
use rusqlite::{OptionalExtension, Row};
use serde_json::{Map, Value, json};

use crate::auth::{Passwords, Tokens};
use crate::db::{Db, DbError};

const MAX_BODY: usize = 64 * 1024;
const MAX_URL: usize = 8 * 1024;
/// Paths the server itself answers, so a link there could never be followed.
const RESERVED_SLUGS: [&str; 1] = ["healthz"];

struct App {
    db: Db,
    passwords: Passwords,
    tokens: Tokens,
}

type Shared = State<Arc<App>>;
type Body = Result<Bytes, BytesRejection>;
type SlugPath = Result<Path<String>, PathRejection>;

/// Opens (creating if needed) the database and builds the router.
pub fn app(db_path: &str, secret: &[u8]) -> Result<Router, String> {
    let state = Arc::new(App {
        db: Db::open(db_path).map_err(|e| format!("cannot open {db_path}: {}", e.0))?,
        passwords: Passwords::new()?,
        tokens: Tokens::new(secret)?,
    });
    Ok(Router::new()
        .route("/healthz", get(|| async { "ok" }))
        .route("/api/signup", post(signup))
        .route("/api/login", post(login))
        .route("/api/links", post(create_link).get(list_links))
        .route("/api/links/{slug}", get(get_link).delete(delete_link))
        // HEAD gets its own handler so that probing a link isn't a click.
        .route("/{slug}", get(redirect).head(peek))
        .fallback(|| async { Error::NotFound })
        .method_not_allowed_fallback(|| async {
            Error::Message(StatusCode::METHOD_NOT_ALLOWED, "method not allowed")
        })
        .layer(DefaultBodyLimit::max(MAX_BODY))
        .with_state(state))
}

// ---- errors ----

enum Error {
    Message(StatusCode, &'static str),
    Invalid(Map<String, Value>),
    NotFound,
    Internal(String),
}

impl From<DbError> for Error {
    fn from(e: DbError) -> Self {
        Error::Internal(e.0)
    }
}

impl From<String> for Error {
    fn from(e: String) -> Self {
        Error::Internal(e)
    }
}

fn reply(status: StatusCode, body: Value) -> Response {
    (
        status,
        [(header::CONTENT_TYPE, "application/json")],
        body.to_string(),
    )
        .into_response()
}

impl IntoResponse for Error {
    fn into_response(self) -> Response {
        match self {
            Error::Message(status, m) => reply(status, json!({ "error": m })),
            Error::Invalid(errors) => reply(
                StatusCode::UNPROCESSABLE_ENTITY,
                json!({ "errors": errors }),
            ),
            Error::NotFound => reply(StatusCode::NOT_FOUND, json!({ "error": "not found" })),
            Error::Internal(e) => {
                eprintln!("shortener: internal error: {e}");
                reply(
                    StatusCode::INTERNAL_SERVER_ERROR,
                    json!({ "error": "internal error" }),
                )
            }
        }
    }
}

// ---- input ----

/// The body as a JSON object, whatever the Content-Type says.
fn object(body: Body) -> Result<Map<String, Value>, Error> {
    let bytes = body.map_err(|e| {
        if e.status() == StatusCode::PAYLOAD_TOO_LARGE {
            Error::Message(e.status(), "request body too large")
        } else {
            Error::Message(StatusCode::BAD_REQUEST, "could not read request body")
        }
    })?;
    match serde_json::from_slice(&bytes) {
        Ok(Value::Object(map)) => Ok(map),
        Ok(_) => Err(Error::Message(
            StatusCode::BAD_REQUEST,
            "body must be a JSON object",
        )),
        Err(_) => Err(Error::Message(StatusCode::BAD_REQUEST, "malformed JSON")),
    }
}

fn take_string(map: &mut Map<String, Value>, key: &str) -> Option<String> {
    match map.remove(key) {
        Some(Value::String(s)) => Some(s),
        _ => None,
    }
}

fn valid_email(email: &str) -> bool {
    email
        .rsplit_once('@')
        .is_some_and(|(_, domain)| domain.contains('.'))
}

fn valid_slug(slug: &str) -> bool {
    (3..=32).contains(&slug.len())
        && slug
            .bytes()
            .all(|b| b.is_ascii_lowercase() || b.is_ascii_digit() || b == b'-')
}

/// Control characters are refused: the URL goes into a `Location` header.
fn valid_url(url: &str) -> bool {
    (url.starts_with("http://") || url.starts_with("https://"))
        && url.len() <= MAX_URL
        && !url.chars().any(char::is_control)
}

fn random_slug() -> String {
    const ALPHABET: &[u8] = b"abcdefghijklmnopqrstuvwxyz0123456789";
    let mut rng = rand::rng();
    (0..7)
        .map(|_| ALPHABET[rng.random_range(0..ALPHABET.len())] as char)
        .collect()
}

/// The caller, from a valid bearer token.
struct User(i64);

impl FromRequestParts<Arc<App>> for User {
    type Rejection = Error;

    async fn from_request_parts(parts: &mut Parts, app: &Arc<App>) -> Result<Self, Error> {
        parts
            .headers
            .get(header::AUTHORIZATION)
            .and_then(|v| v.to_str().ok())
            .and_then(|v| v.split_once(' '))
            .filter(|(scheme, _)| scheme.eq_ignore_ascii_case("bearer"))
            .and_then(|(_, token)| app.tokens.verify(token.trim()))
            .map(User)
            .ok_or(Error::Message(StatusCode::UNAUTHORIZED, "unauthorized"))
    }
}

// ---- accounts ----

async fn signup(State(app): Shared, body: Body) -> Result<Response, Error> {
    let mut body = object(body)?;
    let email = take_string(&mut body, "email").filter(|e| valid_email(e));
    let password = take_string(&mut body, "password").filter(|p| p.chars().count() >= 8);
    let (Some(email), Some(password)) = (&email, &password) else {
        let mut errors = Map::new();
        if email.is_none() {
            errors.insert("email".into(), "must be a valid email address".into());
        }
        if password.is_none() {
            errors.insert("password".into(), "must be at least 8 characters".into());
        }
        return Err(Error::Invalid(errors));
    };

    let email = email.to_lowercase();
    let taken = Error::Message(StatusCode::CONFLICT, "email already taken");
    let lookup = email.clone();
    // Cheap early answer; the unique index below is what guarantees it.
    let exists = app
        .db
        .read(move |c| {
            c.prepare_cached("SELECT 1 FROM users WHERE email = ?1")?
                .exists([lookup])
        })
        .await?;
    if exists {
        return Err(taken);
    }
    let hash = app.passwords.hash(password.clone()).await?;
    let id = app
        .db
        .write(move |c| {
            c.prepare_cached(
                "INSERT INTO users (email, password_hash) VALUES (?1, ?2)
                 ON CONFLICT(email) DO NOTHING RETURNING id",
            )?
            .query_row((email, hash), |r| r.get::<_, i64>(0))
            .optional()
        })
        .await?
        .ok_or(taken)?;
    Ok(reply(StatusCode::CREATED, json!({ "id": id })))
}

async fn login(State(app): Shared, body: Body) -> Result<Response, Error> {
    let mut body = object(body)?;
    let wrong = || Error::Message(StatusCode::UNAUTHORIZED, "wrong email or password");
    let (Some(email), Some(password)) = (
        take_string(&mut body, "email"),
        take_string(&mut body, "password"),
    ) else {
        return Err(wrong());
    };
    let email = email.to_lowercase();
    let user = app
        .db
        .read(move |c| {
            c.prepare_cached("SELECT id, password_hash FROM users WHERE email = ?1")?
                .query_row([email], |r| {
                    Ok((r.get::<_, i64>(0)?, r.get::<_, String>(1)?))
                })
                .optional()
        })
        .await?;
    let (id, hash) = match user {
        Some((id, hash)) => (Some(id), Some(hash)),
        None => (None, None),
    };
    match (app.passwords.verify(password, hash).await?, id) {
        (true, Some(id)) => Ok(reply(
            StatusCode::OK,
            json!({ "token": app.tokens.issue(id) }),
        )),
        _ => Err(wrong()),
    }
}

// ---- links ----

fn link(slug: &str, url: &str, clicks: i64) -> Value {
    json!({ "slug": slug, "url": url, "clicks": clicks })
}

fn link_row(r: &Row) -> rusqlite::Result<Value> {
    Ok(link(
        &r.get::<_, String>(0)?,
        &r.get::<_, String>(1)?,
        r.get(2)?,
    ))
}

async fn create_link(User(user): User, State(app): Shared, body: Body) -> Result<Response, Error> {
    let mut body = object(body)?;
    let url = take_string(&mut body, "url").filter(|u| valid_url(u));
    let slug = match body.remove("slug") {
        None | Some(Value::Null) => Ok(None),
        Some(Value::String(s)) if valid_slug(&s) => Ok(Some(s)),
        Some(_) => Err(()),
    };
    let (Some(url), Ok(slug)) = (&url, &slug) else {
        let mut errors = Map::new();
        if url.is_none() {
            errors.insert("url".into(), "must be an http:// or https:// URL".into());
        }
        if slug.is_err() {
            errors.insert("slug".into(), "must be 3 to 32 of a-z, 0-9 and -".into());
        }
        return Err(Error::Invalid(errors));
    };
    let (url, chosen) = (url.clone(), slug.clone());

    let stored_url = url.clone();
    let created = app
        .db
        .write(move |c| {
            let mut insert =
                c.prepare_cached("INSERT INTO links (slug, user_id, url) VALUES (?1, ?2, ?3)")?;
            let mut try_insert = |slug: &str| match insert.execute((slug, user, &stored_url)) {
                Ok(_) => Ok(true),
                // Only the slug can clash; a bad user id is a different code.
                Err(rusqlite::Error::SqliteFailure(e, _))
                    if e.extended_code.get() == rusqlite::ffi::SQLITE_CONSTRAINT_UNIQUE =>
                {
                    Ok(false)
                }
                Err(e) => Err(e),
            };
            if let Some(slug) = chosen {
                let free = !RESERVED_SLUGS.contains(&slug.as_str()) && try_insert(&slug)?;
                return Ok(free.then_some(slug));
            }
            for _ in 0..8 {
                let slug = random_slug();
                if try_insert(&slug)? {
                    return Ok(Some(slug));
                }
            }
            Ok(None)
        })
        .await?;
    let slug = created.ok_or(Error::Message(StatusCode::CONFLICT, "slug already taken"))?;
    Ok(reply(StatusCode::CREATED, link(&slug, &url, 0)))
}

async fn list_links(User(user): User, State(app): Shared) -> Result<Response, Error> {
    let links = app
        .db
        .read(move |c| {
            c.prepare_cached(
                "SELECT slug, url, clicks FROM links WHERE user_id = ?1 ORDER BY id DESC",
            )?
            .query_map([user], link_row)?
            .collect::<rusqlite::Result<Vec<_>>>()
        })
        .await?;
    Ok(reply(StatusCode::OK, Value::Array(links)))
}

/// A path segment that could name a link.
fn slug_of(path: SlugPath) -> Result<String, Error> {
    match path {
        Ok(Path(slug)) if valid_slug(&slug) => Ok(slug),
        _ => Err(Error::NotFound),
    }
}

async fn get_link(User(user): User, State(app): Shared, path: SlugPath) -> Result<Response, Error> {
    let slug = slug_of(path)?;
    let found = app
        .db
        .read(move |c| {
            c.prepare_cached(
                "SELECT slug, url, clicks FROM links WHERE slug = ?1 AND user_id = ?2",
            )?
            .query_row((slug, user), link_row)
            .optional()
        })
        .await?;
    Ok(reply(StatusCode::OK, found.ok_or(Error::NotFound)?))
}

async fn delete_link(
    User(user): User,
    State(app): Shared,
    path: SlugPath,
) -> Result<StatusCode, Error> {
    let slug = slug_of(path)?;
    let deleted = app
        .db
        .write(move |c| {
            c.prepare_cached("DELETE FROM links WHERE slug = ?1 AND user_id = ?2")?
                .execute((slug, user))
        })
        .await?;
    if deleted == 0 {
        return Err(Error::NotFound);
    }
    Ok(StatusCode::NO_CONTENT)
}

// ---- redirect (hot path) ----

fn found(url: Option<String>) -> Result<Response, Error> {
    let url = url.ok_or(Error::NotFound)?;
    let location = HeaderValue::try_from(url).map_err(|e| Error::Internal(e.to_string()))?;
    Ok((StatusCode::FOUND, [(header::LOCATION, location)]).into_response())
}

async fn redirect(State(app): Shared, path: SlugPath) -> Result<Response, Error> {
    found(app.db.click(slug_of(path)?).await?)
}

async fn peek(State(app): Shared, path: SlugPath) -> Result<Response, Error> {
    let slug = slug_of(path)?;
    let url = app
        .db
        .read(move |c| {
            c.prepare_cached("SELECT url FROM links WHERE slug = ?1")?
                .query_row([slug], |r| r.get(0))
                .optional()
        })
        .await?;
    found(url)
}
