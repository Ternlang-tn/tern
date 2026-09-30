// Word frequency: build ~5M words of text, split it, count the words in a map, report the top 10.
use std::collections::HashMap;
fn next(x: &mut i64) -> i64 {
    *x = x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
    (*x >> 33) & 0x7fffffff
}

fn main() {
    let mut x: i64 = 12345;
    let mut vocab: Vec<String> = Vec::new();
    for _ in 0..20000 {
        let k = 3 + next(&mut x) % 8;
        let mut w = String::new();
        for _ in 0..k {
            w.push((97 + next(&mut x) % 26) as u8 as char);
        }
        vocab.push(w);
    }
    let mut text = String::new();
    for _ in 0..5_000_000 {
        let r = next(&mut x) % 20000;
        let r = r * (next(&mut x) % 20000) / 20000;
        text += &vocab[r as usize];
        text += " ";
    }
    let mut counts: HashMap<&str, i64, foldhash::fast::RandomState> = HashMap::default();
    for w in text.split(' ') {
        if !w.is_empty() {
            *counts.entry(w).or_insert(0) += 1;
        }
    }
    let mut all: Vec<(&str, i64)> = counts.iter().map(|(w, n)| (*w, *n)).collect();
    all.sort_by(|a, b| b.1.cmp(&a.1).then(a.0.cmp(b.0)));
    for (w, n) in &all[..10] {
        println!("{} {}", w, n);
    }
    println!("{} {}", counts.len(), text.len());
}
