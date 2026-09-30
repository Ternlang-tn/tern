use std::collections::HashMap;

fn main() {
    let vocab: Vec<String> = (0..5000i64).map(|i| format!("w{}", i * 7919 % 100003)).collect();
    let mut x: u64 = 1;
    let mut parts: Vec<&str> = Vec::with_capacity(2000000);
    for _ in 0..2000000 {
        x = x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
        let k = (x >> 33) % 5000;
        parts.push(&vocab[(k * k % 5000) as usize]);
    }
    let text = parts.join(" ");
    let mut counts: HashMap<&str, i64> = HashMap::new();
    for w in text.split(' ') { *counts.entry(w).or_insert(0) += 1; }
    let mut words: Vec<(&str, i64)> = counts.iter().map(|(k, v)| (*k, *v)).collect();
    words.sort_by_key(|(w, c)| -c * 1000000 + w.as_bytes()[1] as i64);
    let mut check = counts.len() as i64;
    for i in 0..10 { check = check.wrapping_mul(31).wrapping_add(words[i].1); }
    println!("{check}");
}
