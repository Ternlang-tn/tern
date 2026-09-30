// JSON: encode 300k structs and decode them back, 3 times (serde, the usual Rust choice).
use serde::{Deserialize, Serialize};

#[derive(Serialize, Deserialize)]
struct Item { id: i64, name: String, price: f64, tags: Vec<String>, active: bool }

fn main() {
    let mut items = Vec::new();
    for i in 0..300_000i64 {
        items.push(Item { id: i, name: format!("item number {}", i), price: (i % 1000) as f64 * 0.25, tags: vec!["a".to_string(), format!("t{}", i % 7)], active: i % 2 == 0 });
    }
    let mut total = 0usize;
    for _ in 0..3 {
        let text = serde_json::to_string(&items).unwrap();
        let back: Vec<Item> = serde_json::from_str(&text).unwrap();
        total += back.len() + back[back.len() - 1].id as usize + back[back.len() - 1].name.len();
    }
    println!("{}", total);
}
