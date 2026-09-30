// An int-keyed map under churn: insert 2M keys, look them all up, update, remove half, sum.
use std::collections::HashMap;

fn main() {
    let mut m: HashMap<i64, i64, foldhash::fast::RandomState> = HashMap::default();
    let mut x: i64 = 7;
    let mut keys: Vec<i64> = Vec::new();
    for i in 0..2_000_000i64 {
        x = x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
        let k = (x >> 20) & 0xffffffffff;
        keys.push(k);
        m.insert(k, i);
    }
    let mut hits = 0i64;
    for _ in 0..3 {
        for k in &keys {
            if let Some(v) = m.get_mut(k) {
                hits += 1;
                *v += 1;
            }
        }
    }
    for (i, k) in keys.iter().enumerate() {
        if i % 2 == 0 {
            m.remove(k);
        }
    }
    let s: i64 = m.values().map(|v| v % 1000).sum();
    println!("{} {} {}", m.len(), hits, s);
}
