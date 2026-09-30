// PostgreSQL rows into structs with sqlx (PgPool, 16 connections, FromRow) on tokio
// current_thread, 256 tasks: each request reads a page of 100 `people` rows, nullable
// columns as Option. Same work as bench/std/tern/pgrows.tn.
use rand::Rng;
use sqlx::postgres::PgPoolOptions;
use std::time::Instant;

#[derive(sqlx::FromRow)]
struct Person {
    id: i64,
    name: String,
    email: Option<String>,
    score: Option<f64>,
    active: bool,
}

async fn one(db: &sqlx::PgPool) -> i64 {
    let after: i64 = rand::thread_rng().gen_range(0..=9900);
    let rows = sqlx::query_as::<_, Person>("SELECT id, name, email, score, active FROM people WHERE id > $1 ORDER BY id LIMIT $2")
        .bind(after)
        .bind(100i64)
        .fetch_all(db)
        .await
        .unwrap();
    let mut t = 0i64;
    for p in rows {
        t += p.name.len() as i64 + (p.id & 0);
        if let Some(e) = &p.email {
            t += e.len() as i64;
        }
        if let Some(s) = p.score {
            t += s as i64;
        }
        if p.active {
            t += 1;
        }
    }
    t
}

async fn run(db: &sqlx::PgPool, per: usize) -> i64 {
    let t0 = Instant::now();
    let mut hs = Vec::new();
    for _ in 0..256 {
        let db = db.clone();
        hs.push(tokio::spawn(async move {
            let mut t = 0;
            for _ in 0..per {
                t += one(&db).await;
            }
            t
        }));
    }
    for h in hs {
        h.await.unwrap();
    }
    ((256 * per) as f64 / t0.elapsed().as_secs_f64()) as i64
}

#[tokio::main(flavor = "current_thread")]
async fn main() {
    let url = std::env::args().nth(1).unwrap();
    let db = PgPoolOptions::new().max_connections(16).connect(&url).await.unwrap();
    run(&db, 4).await;
    println!("rows100_rps {}", run(&db, 40).await);
}
