#[derive(Clone)]
struct Rec { id: i64, score: i64 }

fn main() {
    let mut x: u64 = 1;
    let mut recs = Vec::with_capacity(1000000);
    for i in 0..1000000i64 {
        x = x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
        recs.push(Rec { id: i, score: ((x >> 33) % 1000000) as i64 });
    }
    let mut names = Vec::with_capacity(200000);
    for _ in 0..200000 {
        x = x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
        names.push(format!("n{}", (x >> 33) % 1000000));
    }
    let mut check: i64 = 0;
    for _ in 0..3 {
        let mut by = recs.clone();
        by.sort_by_key(|r| r.score);
        check += by[0].id + by[by.len() - 1].id + by[500000].score + by[500000].id;
        let mut ns = names.clone();
        ns.sort();
        check += ns[0].len() as i64 + ns[ns.len() - 1].len() as i64 + ns[100000].as_bytes()[1] as i64;
    }
    println!("{check}");
}
