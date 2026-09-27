// Rust with only the standard library: scoped threads over chunks.
fn collatz(mut n: i64) -> i64 {
    let mut steps = 0;
    while n != 1 {
        n = if n % 2 == 0 { n / 2 } else { 3 * n + 1 };
        steps += 1;
    }
    steps
}

fn main() {
    let n = 2_000_000usize;
    let mut out = vec![0i64; n];
    let threads = std::thread::available_parallelism().unwrap().get();
    let chunk = n.div_ceil(threads);
    std::thread::scope(|s| {
        for (c, part) in out.chunks_mut(chunk).enumerate() {
            s.spawn(move || {
                for (k, o) in part.iter_mut().enumerate() {
                    *o = collatz((c * chunk + k) as i64 + 1);
                }
            });
        }
    });
    let total: i64 = out.iter().sum();
    println!("{}", total);
}
