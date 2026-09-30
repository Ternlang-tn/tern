// PostgreSQL rows into structs with tokio-postgres + deadpool-postgres (16 connections,
// prepare_cached) on tokio current_thread, 256 spawned tasks: each request reads a page of
// 100 `people` rows, nullable columns as Option. Same work as bench/std/tern/pgrows.tn.
use deadpool_postgres::{Manager, ManagerConfig, Pool, RecyclingMethod};
use rand::Rng;
use std::time::Instant;
use tokio_postgres::NoTls;

struct Person {
    id: i64,
    name: String,
    email: Option<String>,
    score: Option<f64>,
    active: bool,
}

async fn page(db: &Pool, after: i64) -> Vec<Person> {
    let c = db.get().await.unwrap();
    let st = c.prepare_cached("SELECT id, name, email, score, active FROM people WHERE id > $1 ORDER BY id LIMIT $2").await.unwrap();
    let rows = c.query(&st, &[&after, &100i64]).await.unwrap();
    rows.iter()
        .map(|r| Person { id: r.get(0), name: r.get(1), email: r.get(2), score: r.get(3), active: r.get(4) })
        .collect()
}

async fn one(db: &Pool) -> i64 {
    let after = rand::thread_rng().gen_range(0..=9900);
    let mut t = 0i64;
    for p in page(db, after).await {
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

async fn run(db: &Pool, per: usize) -> i64 {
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
    let cfg: tokio_postgres::Config = url.parse().unwrap();
    let mgr = Manager::from_config(cfg, NoTls, ManagerConfig { recycling_method: RecyclingMethod::Fast });
    let db = Pool::builder(mgr).max_size(16).build().unwrap();
    run(&db, 4).await;
    println!("rows100_rps {}", run(&db, 40).await);
}
