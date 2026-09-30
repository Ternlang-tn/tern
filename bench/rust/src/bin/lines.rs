// Text in and out: format 2M CSV lines, then split and parse them back.
use std::fmt::Write;

fn main() {
    let mut out = String::new();
    for i in 0..2_000_000i64 {
        writeln!(out, "{},{},user{},{}", i, i * 7 % 1000003, i % 1000, i % 3 == 0).unwrap();
    }
    let (mut total, mut names, mut trues) = (0i64, 0i64, 0i64);
    for line in out.split('\n') {
        if line.is_empty() {
            continue;
        }
        let f: Vec<&str> = line.split(',').collect();
        total += f[0].parse::<i64>().unwrap_or(0) + f[1].parse::<i64>().unwrap_or(0);
        if f[2].ends_with('7') {
            names += 1;
        }
        if f[3] == "true" {
            trues += 1;
        }
    }
    println!("{} {} {} {}", out.len(), total, names, trues);
}
