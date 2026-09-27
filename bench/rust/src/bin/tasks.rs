// Rust's best tool for this: rayon's parallel iterators.
use rayon::prelude::*;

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
    out.par_iter_mut().enumerate().for_each(|(i, o)| *o = collatz(i as i64 + 1));
    let total: i64 = out.iter().sum();
    println!("{}", total);
}
