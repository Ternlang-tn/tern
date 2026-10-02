// CSV throughput: the same work as bench/std/tern/csv.tn (the csv crate)
use std::time::Instant;

fn rows(quoted: bool) -> Vec<Vec<String>> {
    let words = ["alpha", "beta", "gamma", "delta", "epsilon", "zeta", "eta", "theta"];
    let odd = ["a, b", "say \"hi\"", "two\nlines", "x,\"y\""];
    let mut x: u64 = 12345;
    let mut out = Vec::new();
    let mut total = 0;
    while total < 40_000_000 {
        let mut row = Vec::with_capacity(8);
        for j in 0..8 {
            x = x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
            let v = ((x as i64 >> 33) & 0x7fffffff) as usize;
            let f = if j % 3 == 0 {
                (v % 1000000).to_string()
            } else if j % 3 == 1 {
                format!("{}.{}", v % 100000, v % 100)
            } else if quoted && v % 4 == 0 {
                odd[(v / 4) % 4].to_string()
            } else {
                words[v % 8].to_string()
            };
            total += f.len() + 1;
            row.push(f);
        }
        out.push(row);
    }
    out
}

fn mbps(n: usize, bytes: usize, secs: f64) -> usize { (((n * bytes) as f64) / secs / 1e6) as usize }

fn main() {
    let runs = 5;
    for name in ["plain", "quoted"] {
        let rs = rows(name == "quoted");
        let mut text = Vec::new();
        let t = Instant::now();
        for _ in 0..runs {
            let mut w = csv::WriterBuilder::new().from_writer(Vec::new());
            for r in &rs {
                w.write_record(r).unwrap();
            }
            text = w.into_inner().unwrap();
        }
        println!("{}_write_MBps {} {}", name, mbps(runs, text.len(), t.elapsed().as_secs_f64()), text.len());
        let mut n = 0;
        let t = Instant::now();
        for _ in 0..runs {
            let mut rd = csv::ReaderBuilder::new().has_headers(false).from_reader(&text[..]);
            let mut rec = csv::StringRecord::new();
            while rd.read_record(&mut rec).unwrap() {
                for f in rec.iter() {
                    n += f.len();
                }
            }
        }
        println!("{}_stream_MBps {} {}", name, mbps(runs, text.len(), t.elapsed().as_secs_f64()), n);
        let mut n = 0;
        let t = Instant::now();
        for _ in 0..runs {
            let mut rd = csv::ReaderBuilder::new().has_headers(false).from_reader(&text[..]);
            let all: Vec<Vec<String>> = rd.records().map(|r| r.unwrap().iter().map(|s| s.to_string()).collect()).collect();
            n += all.len();
        }
        println!("{}_all_MBps {} {}", name, mbps(runs, text.len(), t.elapsed().as_secs_f64()), n);
    }
}
