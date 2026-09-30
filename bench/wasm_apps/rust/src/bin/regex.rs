fn main() {
    let mut parts: Vec<String> = Vec::with_capacity(200000);
    let mut x: u64 = 1;
    for i in 0..200000u64 {
        x = x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
        let k = (x >> 33) % 100;
        if k < 10 { parts.push(format!("user{i}@site{}.com", i % 97)); } else { parts.push(format!("word{k}")); }
    }
    let text = parts.join(" ");
    let r = regex::Regex::new(r"[a-z0-9]+@[a-z0-9]+\.com").unwrap();
    let mut check: i64 = 0;
    for _ in 0..5 {
        for m in r.find_iter(&text) { check += (m.end() - m.start()) as i64; }
        check += 1;
    }
    println!("{check}");
}
