// regex throughput: the same work as bench/std/tern/regex.tn
use regex::Regex;
use std::time::Instant;

fn text() -> String {
    let words = ["the", "quick", "brown", "fox", "error:", "Warning", "request", "id=42", "data", "2026-09-28", "user", "ada@acme.com", "bob.smith+tag@mail.example.org", "FATAL", "12345", "timeout", "retrying", "Sherlock", "latency", "ok"];
    let mut x: i64 = 42;
    let mut out = String::new();
    for i in 0..1_000_000 {
        x = (x * 1103515245 + 12345) % 2147483648;
        out.push_str(words[((x / 65536) % words.len() as i64) as usize]);
        out.push(if i % 12 == 11 { '\n' } else { ' ' });
    }
    out
}

fn mbps(n: usize, bytes: usize, dt: f64) -> i64 { ((n * bytes) as f64 / dt / 1e6) as i64 }

fn main() {
    let t = text();
    let runs = 5;
    let cases = [("literal", "Sherlock"), ("email", r"[\w.+-]+@[\w-]+\.[\w.]+"), ("words_ci", r"(?i)error|warning|fatal"), ("digits", r"\b\d+\b")];
    for (name, p) in cases {
        // (?-u): ASCII \w \d \b, like Go and Tern
        let r = Regex::new(&format!("(?-u){}", p)).unwrap();
        let mut n = 0;
        let s = Instant::now();
        for _ in 0..runs {
            n = r.find_iter(&t).count();
        }
        println!("{}_MBps {} {}", name, mbps(runs, t.len(), s.elapsed().as_secs_f64()), n);
    }
    let dates = Regex::new(r"(\d{4})-(\d{2})-(\d{2})").unwrap();
    let mut sum = 0;
    let s = Instant::now();
    for _ in 0..runs {
        sum = 0;
        for c in dates.captures_iter(&t) {
            sum += c[2].parse::<i64>().unwrap();
        }
    }
    println!("captures_MBps {} {}", mbps(runs, t.len(), s.elapsed().as_secs_f64()), sum);
    let ws = Regex::new(r"(?-u)\s+").unwrap();
    let mut out = String::new();
    let s = Instant::now();
    for _ in 0..runs {
        out = ws.replace_all(&t, "_").into_owned();
    }
    println!("replace_MBps {} {}", mbps(runs, t.len(), s.elapsed().as_secs_f64()), out.len());
}
