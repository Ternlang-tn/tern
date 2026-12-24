//! SQLite access.
//!
//! All writes go through one thread that owns the only writing connection.
//! Redirect clicks that are queued at the same moment are applied in a single
//! transaction (group commit), and each redirect is answered only after its
//! transaction has committed. Reads use a small pool of separate connections,
//! which WAL mode lets run alongside the writer.

use std::collections::HashMap;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::Duration;

use rusqlite::{Connection, OpenFlags, OptionalExtension, TransactionBehavior};
use tokio::sync::{mpsc, oneshot};

const SCHEMA: &str = "
CREATE TABLE IF NOT EXISTS users (
    id            INTEGER PRIMARY KEY AUTOINCREMENT,
    email         TEXT NOT NULL UNIQUE,  -- stored lowercased
    password_hash TEXT NOT NULL
);
CREATE TABLE IF NOT EXISTS links (
    id      INTEGER PRIMARY KEY AUTOINCREMENT,
    slug    TEXT NOT NULL UNIQUE,
    user_id INTEGER NOT NULL REFERENCES users(id),
    url     TEXT NOT NULL,
    clicks  INTEGER NOT NULL DEFAULT 0
);
CREATE INDEX IF NOT EXISTS links_by_user ON links(user_id, id);
";

const QUEUE_DEPTH: usize = 8192;
const MAX_BATCH: usize = 2048;
const READERS: usize = 4;

#[derive(Debug)]
pub struct DbError(pub String);

impl From<rusqlite::Error> for DbError {
    fn from(e: rusqlite::Error) -> Self {
        DbError(e.to_string())
    }
}

type ClickReply = oneshot::Sender<Result<Option<String>, DbError>>;
type WriteJob = Box<dyn FnOnce(&mut Connection) + Send>;

enum Job {
    Click { slug: String, reply: ClickReply },
    Write(WriteJob),
}

#[derive(Clone)]
pub struct Db {
    writer: mpsc::Sender<Job>,
    readers: Arc<Vec<Mutex<Connection>>>,
    next_reader: Arc<AtomicUsize>,
}

fn gone() -> DbError {
    DbError("database writer is not running".into())
}

impl Db {
    pub fn open(path: &str) -> Result<Db, DbError> {
        let writer = Connection::open(path)?;
        writer.busy_timeout(Duration::from_secs(5))?;
        writer.query_row("PRAGMA journal_mode = WAL", [], |_| Ok(()))?;
        // With WAL, NORMAL survives a crash of this process; only power loss or
        // an OS crash can lose the latest commits.
        writer.execute_batch("PRAGMA synchronous = NORMAL; PRAGMA foreign_keys = ON;")?;
        writer.execute_batch(SCHEMA)?;

        let flags = OpenFlags::SQLITE_OPEN_READ_ONLY | OpenFlags::SQLITE_OPEN_NO_MUTEX;
        let readers = (0..READERS)
            .map(|_| {
                let c = Connection::open_with_flags(path, flags)?;
                c.busy_timeout(Duration::from_secs(5))?;
                Ok(Mutex::new(c))
            })
            .collect::<Result<Vec<_>, rusqlite::Error>>()?;

        let (tx, rx) = mpsc::channel(QUEUE_DEPTH);
        thread::Builder::new()
            .name("db-writer".into())
            .spawn(move || write_loop(writer, rx))
            .map_err(|e| DbError(e.to_string()))?;

        Ok(Db {
            writer: tx,
            readers: Arc::new(readers),
            next_reader: Arc::new(AtomicUsize::new(0)),
        })
    }

    /// Counts one click and returns the link's URL, or `None` if there is no
    /// such link. When this returns, the click has been committed.
    pub async fn click(&self, slug: String) -> Result<Option<String>, DbError> {
        let (reply, rx) = oneshot::channel();
        self.writer
            .send(Job::Click { slug, reply })
            .await
            .map_err(|_| gone())?;
        rx.await.map_err(|_| gone())?
    }

    pub async fn write<T, F>(&self, f: F) -> Result<T, DbError>
    where
        T: Send + 'static,
        F: FnOnce(&mut Connection) -> Result<T, rusqlite::Error> + Send + 'static,
    {
        let (reply, rx) = oneshot::channel();
        let job: WriteJob = Box::new(move |conn| {
            let _ = reply.send(f(conn));
        });
        self.writer
            .send(Job::Write(job))
            .await
            .map_err(|_| gone())?;
        Ok(rx.await.map_err(|_| gone())??)
    }

    pub async fn read<T, F>(&self, f: F) -> Result<T, DbError>
    where
        T: Send + 'static,
        F: FnOnce(&Connection) -> Result<T, rusqlite::Error> + Send + 'static,
    {
        let readers = self.readers.clone();
        let i = self.next_reader.fetch_add(1, Ordering::Relaxed) % readers.len();
        tokio::task::spawn_blocking(move || {
            let conn = readers[i].lock().unwrap_or_else(|e| e.into_inner());
            Ok(f(&conn)?)
        })
        .await
        .map_err(|e| DbError(e.to_string()))?
    }
}

fn write_loop(mut conn: Connection, mut rx: mpsc::Receiver<Job>) {
    let mut jobs = Vec::with_capacity(MAX_BATCH);
    // Returns 0 once every sender is gone and the queue has drained.
    while rx.blocking_recv_many(&mut jobs, MAX_BATCH) > 0 {
        let mut clicks: HashMap<String, Vec<ClickReply>> = HashMap::new();
        let mut writes = Vec::new();
        for job in jobs.drain(..) {
            match job {
                Job::Click { slug, reply } => clicks.entry(slug).or_default().push(reply),
                Job::Write(f) => writes.push(f),
            }
        }
        if !clicks.is_empty() {
            commit_clicks(&mut conn, clicks);
        }
        for f in writes {
            f(&mut conn);
        }
    }
}

fn commit_clicks(conn: &mut Connection, clicks: HashMap<String, Vec<ClickReply>>) {
    let result = apply_clicks(conn, &clicks);
    match result {
        Ok(urls) => {
            for (slug, replies) in clicks {
                let url = urls.get(&slug);
                for reply in replies {
                    let _ = reply.send(Ok(url.cloned()));
                }
            }
        }
        Err(e) => {
            eprintln!("shortener: recording clicks failed: {e}");
            for reply in clicks.into_values().flatten() {
                let _ = reply.send(Err(DbError(e.to_string())));
            }
        }
    }
}

/// One transaction for the whole batch; rolled back on any error.
fn apply_clicks(
    conn: &mut Connection,
    clicks: &HashMap<String, Vec<ClickReply>>,
) -> Result<HashMap<String, String>, rusqlite::Error> {
    let tx = conn.transaction_with_behavior(TransactionBehavior::Immediate)?;
    let mut urls = HashMap::with_capacity(clicks.len());
    {
        let mut update = tx.prepare_cached(
            "UPDATE links SET clicks = clicks + ?1 WHERE slug = ?2 RETURNING url",
        )?;
        for (slug, replies) in clicks {
            let url: Option<String> = update
                .query_row((replies.len() as i64, slug), |r| r.get(0))
                .optional()?;
            if let Some(url) = url {
                urls.insert(slug.clone(), url);
            }
        }
    }
    tx.commit()?;
    Ok(urls)
}
