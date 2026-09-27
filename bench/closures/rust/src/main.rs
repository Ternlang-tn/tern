// The same work as closures.tn, in idiomatic Rust (iterators, closures, stable sort).
#[derive(Clone, Copy)]
struct Item { id: i64, score: i64 }

fn main() {
    let n: i64 = 2_000_000;
    let mut items: Vec<Item> = Vec::new();
    let mut seed: i64 = 12345;
    for i in 0..n {
        seed = (seed * 1103515245 + 12345) % 2147483648;
        items.push(Item { id: i, score: seed % 1000000 });
    }
    let bonus = 7;
    let scored: Vec<i64> = items.iter().map(|it| it.score * 3 + bonus).collect();
    let evens: Vec<i64> = scored.iter().copied().filter(|x| x % 2 == 0).collect();
    let mut ranked = items.clone();
    ranked.sort_by_key(|it| it.score);
    let t: i64 = evens.iter().sum();
    println!("{} {} {} {} {}", evens.len(), t, ranked[0].score, ranked[(n - 1) as usize].score, ranked[(n / 2) as usize].id);
    let f = |x: i64| (x * 31 + bonus) % 1000000007;
    let mut acc: i64 = 1;
    for _ in 0..50_000_000 {
        acc = f(acc);
    }
    println!("{}", acc);
}
