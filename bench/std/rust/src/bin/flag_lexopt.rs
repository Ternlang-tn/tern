// Command-line parsing: the same work as bench/std/tern/flag.tn, by hand over lexopt (the
// smallest Rust parser: no derive, no help text, every flag matched in code).
use std::time::Instant;

#[derive(PartialEq)]
enum Mode {
    Fast,
    Safe,
}

struct Opts {
    port: i64,
    host: String,
    rate: f64,
    verbose: bool,
    quiet: bool,
    tag: Vec<String>,
    config: String,
    mode: Mode,
}

fn parse(argv: &[&str]) -> Result<(Opts, Vec<String>), lexopt::Error> {
    use lexopt::prelude::*;
    let mut o = Opts { port: 8080, host: "localhost".into(), rate: 1.0, verbose: false, quiet: false, tag: vec![], config: String::new(), mode: Mode::Fast };
    let mut rest = Vec::new();
    let mut p = lexopt::Parser::from_iter(argv.iter().copied());
    while let Some(arg) = p.next()? {
        match arg {
            Long("port") => o.port = p.value()?.parse()?,
            Long("host") => o.host = p.value()?.string()?,
            Long("rate") => o.rate = p.value()?.parse()?,
            Short('v') | Long("verbose") => o.verbose = true,
            Short('q') | Long("quiet") => o.quiet = true,
            Long("tag") => o.tag.push(p.value()?.string()?),
            Long("config") => o.config = p.value()?.string()?,
            Long("mode") => {
                o.mode = match p.value()?.string()?.to_lowercase().as_str() {
                    "fast" => Mode::Fast,
                    "safe" => Mode::Safe,
                    _ => return Err("--mode: expected fast or safe".into()),
                }
            }
            Value(v) => rest.push(v.string()?),
            _ => return Err(arg.unexpected()),
        }
    }
    Ok((o, rest))
}

fn main() {
    let argv = ["bench", "--port", "9090", "--host=example.com", "-v", "--rate", "2.5", "--tag", "a", "--tag", "b", "--config", "app.toml", "--mode", "safe", "in.txt", "out.txt"];
    let n = 200_000;
    let mut sum: i64 = 0;
    let t = Instant::now();
    for _ in 0..n {
        let (o, rest) = parse(&argv).unwrap();
        sum += o.port + o.tag.len() as i64 + rest.len() as i64 + o.host.len() as i64;
        if o.verbose && o.mode == Mode::Safe {
            sum += 1;
        }
    }
    println!("parse_ns {} {}", t.elapsed().as_nanos() / n as u128, sum);
}
