// Path handling: the same work as bench/std/tern/path.tn, with std::path plus the crates people
// reach for: path-clean (Go's Clean), pathdiff (relative paths), glob (patterns and "**").
use std::path::PathBuf;
use std::time::Instant;

fn paths(n: usize) -> Vec<String> {
    let words = ["alpha", "beta", "gamma", "delta", "src", "lib", "test", "docs"];
    let exts = [".tn", ".tar.gz", "", ".md"];
    let mut x: i64 = 12345;
    let mut next = || {
        x = x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
        ((x as u64) >> 33) as i64 & 0x7fffffff
    };
    let mut out = Vec::with_capacity(n);
    for _ in 0..n {
        let mut v = next();
        let depth = 2 + v % 6;
        let dirty = (v / 16) % 4 == 0;
        let mut s = String::new();
        if (v / 8) % 2 == 0 {
            s.push('/');
        }
        for d in 0..depth {
            v = next();
            if d > 0 {
                s.push('/');
            }
            if dirty {
                match v % 7 {
                    0 => s.push_str("./"),
                    1 => s.push_str("../"),
                    2 => s.push('/'),
                    _ => {}
                }
            }
            s.push_str(words[((v / 8) % 8) as usize]);
            s.push_str(&((v / 64) % 100).to_string());
        }
        v = next();
        s.push_str(exts[(v % 4) as usize]);
        if dirty && v % 3 == 0 {
            s.push('/');
        }
        out.push(s);
    }
    out
}

fn ns(n: usize, t: Instant) -> u128 {
    t.elapsed().as_nanos() / n as u128
}

fn main() {
    let n = 1_000_000;
    let ps = paths(n);
    let runs = 3;
    let mut cs: Vec<PathBuf> = Vec::new();
    let mut sum = 0usize;
    let t = Instant::now();
    for _ in 0..runs {
        let mut out = Vec::new();
        for p in &ps {
            let c = path_clean::clean(p);
            sum += c.as_os_str().len();
            out.push(c);
        }
        cs = out;
    }
    println!("clean_ns {} {}", ns(n * runs, t), sum);
    sum = 0;
    let t = Instant::now();
    for _ in 0..runs {
        for p in &cs {
            sum += p.parent().map_or(0, |d| d.as_os_str().len())
                + p.file_name().map_or(0, |b| b.len())
                + p.extension().map_or(0, |e| e.len() + 1)
                + p.file_stem().map_or(0, |s| s.len());
        }
    }
    println!("split_ns {} {}", ns(n * runs, t), sum);
    sum = 0;
    let t = Instant::now();
    for _ in 0..runs {
        for i in 0..n {
            let b = cs[(i + 1) % n].strip_prefix("/").unwrap_or(&cs[(i + 1) % n]);
            sum += path_clean::clean(cs[i].join(b)).as_os_str().len();
        }
    }
    println!("join_ns {} {}", ns(n * runs, t), sum);
    sum = 0;
    let t = Instant::now();
    for _ in 0..runs {
        for i in 0..n {
            if let Some(x) = pathdiff::diff_paths(&cs[(i * 7 + 3) % n], &cs[i]) {
                sum += x.as_os_str().len();
            }
        }
    }
    println!("rel_ns {} {}", ns(n * runs, t), sum);
    let pats: Vec<glob::Pattern> = ["*.tn", "src*.*", "[a-d]*[0-9].md", "*a*l*0*"]
        .iter()
        .map(|p| glob::Pattern::new(p).unwrap())
        .collect();
    let names: Vec<String> = cs
        .iter()
        .map(|p| p.file_name().map_or(String::new(), |b| b.to_string_lossy().into_owned()))
        .collect();
    sum = 0;
    let t = Instant::now();
    for _ in 0..runs {
        for pat in &pats {
            for s in &names {
                if pat.matches(s) {
                    sum += 1;
                }
            }
        }
    }
    println!("match_ns {} {}", ns(n * runs * pats.len(), t), sum);
    let root = std::env::temp_dir().join(format!("pathbench{}", std::process::id()));
    for i in 0..20000 {
        let d = root.join(format!("d{}/e{}", i % 50, (i / 50) % 20));
        if i < 1000 {
            std::fs::create_dir_all(&d).unwrap();
        }
        let ext = if i % 3 != 0 { ".tn" } else { ".md" };
        std::fs::write(d.join(format!("f{}{}", i, ext)), b"").unwrap();
    }
    let mut best = u128::MAX;
    let mut count = 0;
    for _ in 0..5 {
        let t = Instant::now();
        let m: Vec<PathBuf> = glob::glob(&format!("{}/**/*.tn", root.display()))
            .unwrap()
            .filter_map(Result::ok)
            .collect();
        let dt = t.elapsed().as_micros();
        count = m.len();
        best = best.min(dt);
    }
    println!("glob_ms {} {}", best / 100, count);
    std::fs::remove_dir_all(&root).unwrap();
}
