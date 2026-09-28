// PostgreSQL client benchmark with sqlx (PgPool, 16 connections) on tokio current_thread,
// 256 tasks. Same work as bench/std/tern/pg.tn and bench/std/go/pg.go.
use rand::Rng;
use sqlx::postgres::PgPoolOptions;
use std::time::Instant;

#[derive(sqlx::FromRow)]
struct World {
    id: i32,
    randomnumber: i32,
}

async fn fetch(db: &sqlx::PgPool, id: i32) -> World {
    sqlx::query_as::<_, World>("SELECT id, randomnumber FROM world WHERE id = $1").bind(id).fetch_one(db).await.unwrap()
}

async fn one(db: &sqlx::PgPool, kind: i32) -> i64 {
    if kind == 0 {
        let id = rand::thread_rng().gen_range(1..=10000);
        return fetch(db, id).await.randomnumber as i64;
    }
    let mut t = 0;
    for _ in 0..20 {
        let id = rand::thread_rng().gen_range(1..=10000);
        let w = fetch(db, id).await;
        if kind == 2 {
            let v: i32 = rand::thread_rng().gen_range(1..=10000);
            sqlx::query("UPDATE world SET randomnumber = $1 WHERE id = $2").bind(v).bind(w.id).execute(db).await.unwrap();
        }
        t += w.randomnumber as i64;
    }
    t
}

async fn run(db: &sqlx::PgPool, kind: i32, per: usize) -> i64 {
    let t0 = Instant::now();
    let mut hs = Vec::new();
    for _ in 0..256 {
        let db = db.clone();
        hs.push(tokio::spawn(async move {
            let mut t = 0;
            for _ in 0..per {
                t += one(&db, kind).await;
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
    run(&db, 0, 20).await;
    println!("single_rps {}", run(&db, 0, 200).await);
    println!("queries20_rps {}", run(&db, 1, 20).await);
    println!("updates20_rps {}", run(&db, 2, 5).await);
}
