// Redis client benchmark with the redis crate (tokio, a MultiplexedConnection per task
// group; 16 of them round-robin, like a pool of 16), current_thread, 256 spawned tasks.
use rand::Rng;
use redis::AsyncCommands;
use std::time::Instant;

async fn run(conns: &[redis::aio::MultiplexedConnection], kind: i32, per: usize) -> i64 {
    let t0 = Instant::now();
    let mut hs = Vec::new();
    for i in 0..256 {
        let mut c = conns[i % conns.len()].clone();
        hs.push(tokio::spawn(async move {
            for _ in 0..per {
                if kind == 0 {
                    let k = format!("bench:{}", rand::thread_rng().gen_range(1..=10000));
                    let _: () = c.set(&k, "value").await.unwrap();
                    let _: String = c.get(&k).await.unwrap();
                } else {
                    let mut p = redis::pipe();
                    for _ in 0..10 {
                        p.incr("bench:p", 1);
                    }
                    let _: Vec<i64> = p.query_async(&mut c).await.unwrap();
                }
            }
        }));
    }
    for h in hs {
        h.await.unwrap();
    }
    let ops = if kind == 1 { 256 * per * 10 } else { 256 * per * 2 };
    (ops as f64 / t0.elapsed().as_secs_f64()) as i64
}

#[tokio::main(flavor = "current_thread")]
async fn main() {
    let url = std::env::args().nth(1).unwrap();
    let client = redis::Client::open(url).unwrap();
    let mut conns = Vec::new();
    for _ in 0..16 {
        conns.push(client.get_multiplexed_async_connection().await.unwrap());
    }
    run(&conns, 0, 20).await;
    println!("setget_ops {}", run(&conns, 0, 400).await);
    println!("pipeline10_ops {}", run(&conns, 1, 200).await);
}
