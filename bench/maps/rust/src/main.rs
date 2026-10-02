// bench/maps/maps.tn in Rust: HashMap with foldhash (the fastest common hasher).
use std::collections::HashMap;
type H = foldhash::fast::RandomState;
#[derive(Clone, Copy)] struct P { x: f64, y: f64 }
fn main() {
    let mode = std::env::args().nth(1).unwrap();
    let n: i64 = 2_000_000;
    let mut s: i64 = 0;
    match mode.as_str() {
        "si" => { let mut m: HashMap<String, i64, H> = HashMap::default();
            for i in 0..n { m.insert(format!("user_{}", i * 7919 % 10_000_000), i); }
            for i in 0..n { s += m.get(&format!("user_{}", i * 7919 % 10_000_000)).copied().unwrap_or(0); }
            println!("{} {}", m.len(), s); }
        "is" => { let mut m: HashMap<i64, String, H> = HashMap::default();
            for i in 0..n { m.insert(i * 7919, format!("value-{}", i)); }
            for i in 0..n { s += m.get(&(i * 7919)).map(|v| v.len() as i64).unwrap_or(0); }
            println!("{} {}", m.len(), s); }
        "ss" => { let mut m: HashMap<String, String, H> = HashMap::default();
            for i in 0..n { m.insert(format!("k{}", i * 7919 % 10_000_000), format!("v{}", i)); }
            for i in 0..n { s += m.get(&format!("k{}", i * 7919 % 10_000_000)).map(|v| v.len() as i64).unwrap_or(0); }
            println!("{} {}", m.len(), s); }
        _ => { let mut m: HashMap<i64, P, H> = HashMap::default();
            for i in 0..n { m.insert(i * 7919, P { x: i as f64, y: i as f64 * 0.5 }); }
            let mut f = 0.0; for i in 0..n { f += m.get(&(i * 7919)).map(|p| p.y).unwrap_or(0.0); let _ = m.get(&0).map(|p| p.x); }
            println!("{} {}", m.len(), f as i64); }
    }
}
