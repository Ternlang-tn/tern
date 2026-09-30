const N: usize = 10_000_000;

fn main() {
    let mode = std::env::args().nth(1).unwrap();
    let mut xs: Vec<i64> = Vec::new();
    let mut s: u64 = 12345;
    for _ in 0..N {
        s = s.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
        xs.push(((s >> 33) % 1000000) as i64);
    }
    let mut fs: Vec<f64> = xs.iter().map(|&x| x as f64 * 0.5).collect();
    let mut t: i64 = 0;
    let mut tf: f64 = 0.0;
    match mode.as_str() {
        "sumi" => for r in 0..200 { xs[r] = r as i64; t += xs.iter().sum::<i64>(); },
        "sumf" => for r in 0..200 { fs[r] = r as f64; tf += fs.iter().sum::<f64>(); },
        "maxi" => for r in 0..200 {
            xs[r] = 2000000 + r as i64;
            t += xs.iter().max().unwrap() + xs.iter().min().unwrap();
        },
        "maxf" => for r in 0..200 {
            fs[r] = 2000000.0 + r as f64;
            tf += fs.iter().cloned().fold(f64::NEG_INFINITY, f64::max) + fs.iter().cloned().fold(f64::INFINITY, f64::min);
        },
        "sorted" => for r in 0..5 {
            xs[r] = r as i64;
            let mut ys = xs.clone();
            ys.sort();
            t += ys[N / 2] + ys[r];
        },
        "sorted_unstable" => for r in 0..5 {
            xs[r] = r as i64;
            let mut ys = xs.clone();
            ys.sort_unstable();
            t += ys[N / 2] + ys[r];
        },
        "reversed" => for r in 0..20 {
            xs[r] = r as i64;
            let ys: Vec<i64> = xs.iter().rev().copied().collect();
            t += ys[r] + ys[N - 1 - r];
        },
        "reversed_small" => {
            let mut small: Vec<i64> = xs[..1000].to_vec();
            for r in 0..200000usize {
                small[r % 1000] = r as i64;
                let ys: Vec<i64> = small.iter().rev().copied().collect();
                t += ys[r % 1000];
            }
        }
        _ => {}
    }
    println!("{} {}", t, tf);
}
