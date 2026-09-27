fn fib_seq(n: i64) -> i64 {
    if n < 2 { n } else { fib_seq(n - 1) + fib_seq(n - 2) }
}

fn pfib(n: i64) -> i64 {
    if n < 20 { return fib_seq(n); }
    let (a, b) = rayon::join(|| pfib(n - 1), || pfib(n - 2));
    a + b
}

fn main() { println!("{}", pfib(44)); }
