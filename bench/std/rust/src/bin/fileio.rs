// file I/O throughput: the same work as bench/std/tern/fileio.tn
use std::fs::{self, File};
use std::io::{BufRead, BufReader, BufWriter, Read, Write};
use std::time::Instant;

fn mbps(bytes: usize, dt: f64) -> i64 { (bytes as f64 / dt / 1e6) as i64 }

fn read_pieces(path: &std::path::Path, n: usize) -> usize {
    let mut r = BufReader::new(File::open(path).unwrap());
    let mut buf = vec![0u8; n];
    let mut total = 0;
    loop {
        let k = r.read(&mut buf).unwrap();
        if k == 0 { break; }
        total += k;
    }
    total
}

fn main() {
    let dir = std::env::temp_dir().join(format!("fileio{}", std::process::id()));
    fs::create_dir_all(&dir).unwrap();
    let path = dir.join("data.txt");
    let s = Instant::now();
    let mut w = BufWriter::new(File::create(&path).unwrap());
    let mut written = 0;
    for i in 0..2_000_000 {
        let line = format!("line {} the quick brown fox {}\n", i, i * 7 % 1000);
        w.write_all(line.as_bytes()).unwrap();
        written += line.len();
    }
    w.flush().unwrap();
    drop(w);
    println!("put_MBps {} {}", mbps(written, s.elapsed().as_secs_f64()), written);
    let s = Instant::now();
    let mut r = BufReader::new(File::open(&path).unwrap());
    let mut total = 0;
    let mut line = String::new();
    loop {
        line.clear();
        let k = r.read_line(&mut line).unwrap();
        if k == 0 { break; }
        total += k;
    }
    println!("read_line_MBps {} {}", mbps(total, s.elapsed().as_secs_f64()), total);
    let s = Instant::now();
    let total = read_pieces(&path, 65536);
    println!("read_64k_MBps {} {}", mbps(total, s.elapsed().as_secs_f64()), total);
    let s = Instant::now();
    let total = read_pieces(&path, 100);
    println!("read_100_MBps {} {}", mbps(total, s.elapsed().as_secs_f64()), total);
    fs::remove_dir_all(&dir).unwrap();
}
