// PostgreSQL client benchmark with tokio-postgres + deadpool-postgres (16 connections,
// prepare_cached statements) on tokio current_thread, 256 spawned tasks. Same work as
// bench/std/tern/pg.tn, bench/std/go/pg.go and pg.rs (sqlx).
use deadpool_postgres::{Manager, ManagerConfig, Pool, RecyclingMethod};
use rand::Rng;
use std::time::Instant;
use tokio_postgres::NoTls;

async fn fetch(db: &Pool, id: i32) -> (i32, i32) {
    let c = db.get().await.unwrap();
    let st = c.prepare_cached("SELECT id, randomnumber FROM world WHERE id = $1").await.unwrap();
    let row = c.query_one(&st, &[&id]).await.unwrap();
    (row.get(0), row.get(1))
}

async fn one(db: &Pool, kind: i32) -> i64 {
    if kind == 0 {
        let id = rand::thread_rng().gen_range(1..=10000);
        return fetch(db, id).await.1 as i64;
    }
    let mut t = 0;
    for _ in 0..20 {
        let id = rand::thread_rng().gen_range(1..=10000);
        let w = fetch(db, id).await;
        if kind == 2 {
            let v: i32 = rand::thread_rng().gen_range(1..=10000);
            let c = db.get().await.unwrap();
            let st = c.prepare_cached("UPDATE world SET randomnumber = $1 WHERE id = $2").await.unwrap();
            c.execute(&st, &[&v, &w.0]).await.unwrap();
        }
        t += w.1 as i64;
    }
    t
}

async fn run(db: &Pool, kind: i32, per: usize) -> i64 {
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
    let cfg: tokio_postgres::Config = url.parse().unwrap();
    let mgr = Manager::from_config(cfg, NoTls, ManagerConfig { recycling_method: RecyclingMethod::Fast });
    let db = Pool::builder(mgr).max_size(16).build().unwrap();
    run(&db, 0, 20).await;
    println!("single_rps {}", run(&db, 0, 200).await);
    println!("queries20_rps {}", run(&db, 1, 20).await);
    println!("updates20_rps {}", run(&db, 2, 5).await);
}
