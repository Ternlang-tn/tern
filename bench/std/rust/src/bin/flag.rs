// Command-line parsing: the same work as bench/std/tern/flag.tn, with clap's derive API.
use clap::{Parser, ValueEnum};
use std::time::Instant;

#[derive(Clone, Copy, PartialEq, ValueEnum)]
enum Mode {
    Fast,
    Safe,
}

#[derive(Parser)]
#[command(name = "bench", about = "flag parsing")]
struct Opts {
    #[arg(long, default_value_t = 8080)]
    port: i64,
    #[arg(long, default_value = "localhost")]
    host: String,
    #[arg(long, default_value_t = 1.0)]
    rate: f64,
    #[arg(short, long, help = "more output")]
    verbose: bool,
    #[arg(short, long, help = "less output")]
    quiet: bool,
    #[arg(long)]
    tag: Vec<String>,
    #[arg(long, default_value = "")]
    config: String,
    #[arg(long, value_enum, ignore_case = true, default_value_t = Mode::Fast)]
    mode: Mode,
    rest: Vec<String>,
}

fn main() {
    let argv = ["bench", "--port", "9090", "--host=example.com", "-v", "--rate", "2.5", "--tag", "a", "--tag", "b", "--config", "app.toml", "--mode", "safe", "in.txt", "out.txt"];
    if std::env::args().nth(1).as_deref() == Some("--once") {
        let o = Opts::parse();
        println!("{} {}", o.port, o.rest.len());
        return;
    }
    let n = 200_000;
    let mut sum: i64 = 0;
    let t = Instant::now();
    for _ in 0..n {
        let o = Opts::try_parse_from(argv).unwrap();
        sum += o.port + o.tag.len() as i64 + o.rest.len() as i64 + o.host.len() as i64;
        if o.verbose && o.mode == Mode::Safe {
            sum += 1;
        }
    }
    println!("parse_ns {} {}", t.elapsed().as_nanos() / n as u128, sum);
}
