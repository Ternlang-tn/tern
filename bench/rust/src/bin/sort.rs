// Records: sort 1M by a float key and by a string key (stable), then filter + map.
#[derive(Clone)]
struct Rec { name: String, age: i64, score: f64 }

fn main() {
    let mut x: i64 = 99;
    let mut recs: Vec<Rec> = Vec::new();
    for _ in 0..1_000_000 {
        x = x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
        let a = ((x >> 33) & 0x7fffffff) % 90;
        x = x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
        let s = ((x >> 33) & 0x7fffffff) as f64 / 2147483648.0;
        recs.push(Rec { name: format!("user{}", (x >> 20) & 0xfffff), age: a, score: s });
    }
    let mut by_score = recs.clone();
    by_score.sort_by(|a, b| a.score.partial_cmp(&b.score).unwrap());
    let mut by_name = recs.clone();
    by_name.sort_by(|a, b| a.name.cmp(&b.name));
    let adults: Vec<i64> = recs.iter().filter(|r| r.age >= 18).map(|r| r.age).collect();
    let t: i64 = adults.iter().sum();
    println!("{} {} {} {} {} {}", by_score[0].name, by_score[999_999].name, by_name[0].name, by_name[999_999].name, adults.len(), t);
}
