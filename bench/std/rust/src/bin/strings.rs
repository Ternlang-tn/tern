// split throughput: the same work as bench/std/tern/strings.tn (pieces are &str views)
use std::time::Instant;

fn random_text(words: bool) -> String {
    let alpha = "abcdefghijklmnopqrstuvwxyz".repeat(6);
    let mut x: u64 = 12345;
    let mut parts: Vec<&str> = vec![];
    let mut total = 0usize;
    while total < 40_000_000 {
        x = x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
        let mut k = (((x as i64) >> 33) & 0x7fffffff) as usize % 141;
        if words { k = 1 + (((x as i64) >> 33) & 0x7fffffff) as usize % 12; }
        parts.push(&alpha[..k]);
        total += k + 1;
    }
    parts.join(if words { " " } else { "\n" })
}

fn mbps(n: usize, bytes: usize, secs: f64) -> i64 { ((n * bytes) as f64 / secs / 1e6) as i64 }

fn main() {
    let uniform = "The Quick brown fox, jumps over the lazy dog; 12345 ÉTÉ naïve café.\n".repeat(500000);
    let texts = [("uniform", uniform, '\n'), ("lines", random_text(false), '\n'), ("words", random_text(true), ' ')];
    let runs = 20;
    for (name, s, sep) in texts.iter() {
        let mut n = 0usize;
        let t = Instant::now();
        for _ in 0..runs {
            let parts: Vec<&str> = s.split(*sep).collect();
            n += parts.len();
            std::hint::black_box(&parts);
        }
        println!("{}_array_MBps {} {}", name, mbps(runs, s.len(), t.elapsed().as_secs_f64()), n);
        let mut n = 0usize;
        let t = Instant::now();
        for _ in 0..runs {
            for w in s.split(*sep) { n += w.len(); }
        }
        println!("{}_loop_MBps {} {}", name, mbps(runs, s.len(), t.elapsed().as_secs_f64()), n);
    }
}
