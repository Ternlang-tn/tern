// URL handling: the same work as bench/std/tern/url.tn, with the url crate (WHATWG URLs:
// parsing also normalizes) plus form_urlencoded / percent-encoding for queries and escapes.
use std::time::Instant;
use url::Url;

fn urls(n: usize) -> Vec<String> {
    let hosts = ["example.com", "api.example.com", "localhost", "cdn.x.dev", "[::1]", "10.0.0.7"];
    let words = ["users", "orders", "a b", "items", "search", "v2", "caf%C3%A9", "docs"];
    let keys = ["q", "page", "sort", "tag", "id"];
    let mut x: i64 = 99;
    let mut next = || {
        x = x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
        ((x as u64) >> 33) as i64 & 0x7fffffff
    };
    let mut out = Vec::with_capacity(n);
    for _ in 0..n {
        let v = next();
        let mut s = String::from(if v % 2 == 0 { "http://" } else { "https://" });
        if v % 11 == 0 {
            s.push_str("ada:pw@");
        }
        s.push_str(hosts[((v / 2) % 6) as usize]);
        if v % 5 == 0 {
            s.push_str(&format!(":{}", 8000 + v % 1000));
        }
        for _ in 0..1 + (v / 16) % 4 {
            let w = next();
            s.push_str(&format!("/{}{}", words[(w % 8) as usize].replace(' ', "%20"), w % 100));
        }
        for k in 0..(v / 64) % 4 {
            let w = next();
            s.push(if k > 0 { '&' } else { '?' });
            s.push_str(&format!("{}={}{}", keys[(w % 5) as usize], words[((w / 8) % 8) as usize].replace(' ', "+"), w % 1000));
        }
        if v % 7 == 0 {
            s.push_str(&format!("#section-{}", v % 10));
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
    let raw = urls(n);
    let runs = 3;
    let mut parsed: Vec<Url> = Vec::new();
    let mut sum: i64 = 0;
    let t = Instant::now();
    for _ in 0..runs {
        let mut out = Vec::new();
        for s in &raw {
            match Url::parse(s) {
                Ok(u) => {
                    sum += (u.host_str().map_or(0, |h| h.len()) + u.path().len() + u.query().map_or(0, |q| q.len())) as i64 + u.port().map_or(0, |p| p as i64);
                    out.push(u);
                }
                Err(_) => sum -= 1,
            }
        }
        parsed = out;
    }
    println!("parse_ns {} {}", ns(n * runs, t), sum);
    sum = 0;
    let t = Instant::now();
    for _ in 0..runs {
        for u in &parsed {
            sum += u.to_string().len() as i64;
        }
    }
    println!("format_ns {} {}", ns(n * runs, t), sum);
    let refs = ["../up", "next?page=2", "/abs/path", "#frag", "./a/./b/../c"];
    sum = 0;
    let t = Instant::now();
    for _ in 0..runs {
        for (i, u) in parsed.iter().enumerate() {
            sum += u.join(refs[i % 5]).map_or(0, |r| r.as_str().len()) as i64;
        }
    }
    println!("resolve_ns {} {}", ns(n * runs, t), sum);
    sum = 0;
    let t = Instant::now();
    for _ in 0..runs {
        for u in &parsed {
            let pairs: Vec<(String, String)> = u.query_pairs().map(|(k, v)| (k.into_owned(), v.into_owned())).collect();
            sum += pairs.len() as i64;
            for (_, v) in &pairs {
                sum += v.len() as i64;
            }
        }
    }
    println!("query_ns {} {}", ns(n * runs, t), sum);
    sum = 0;
    let t = Instant::now();
    for _ in 0..runs {
        for u in &parsed {
            let e: String = form_urlencoded::byte_serialize(u.path().as_bytes()).collect();
            let d: String = form_urlencoded::parse(format!("x={}", e).as_bytes()).next().map_or(String::new(), |(_, v)| v.into_owned());
            sum += (e.len() + d.len()) as i64;
        }
    }
    println!("escape_ns {} {}", ns(n * runs, t), sum);
}
