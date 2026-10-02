# Linux (epoll): Tern vs Rust vs Go

`tern run bench/linux/run.tn` runs the compute, async, web2 and latency benchmarks inside a
Docker container (`bench/linux/Dockerfile`: Debian trixie, clang 19, Go 1.25.6, Rust 1.95.0,
the same versions as the macOS runs). The checkout is mounted read-only and copied in
(`copy.sh`), and `bin/tern` is built there from `bootstrap/ternc.c`.

**Caveats.** This is Docker Desktop's Linux VM (kernel 6.12 linuxkit, arm64) on the same Apple
M4 Pro as the macOS numbers, not bare metal. It exercises the Linux code paths (epoll,
eventfd, glibc, transparent huge pages), but absolute numbers include the VM's overhead: page
faults and memory-heavy work in particular cost more (see `Vec<bool>` in the sieve). The
container is pinned to 4 of the VM's CPUs (`--cpuset-cpus=0-3`, not a CFS quota, which would
add throttling stalls to the latency numbers). The web load generator gets 3 of them, so the
web throughput numbers are partly limited by the generator; CPU per request is the more
robust measure there. Run 2026-09-28 11:54-12:20, 5 interleaved runs (web: 3 rounds). The VM's
load average was 1-5 and the host's 6-8. Compiler: the checkout as of 11:54 (HEAD 2fa4b11
plus working-tree changes, `git status --short` md5 cd64ff9a; the macOS `bin/tern` of
10:58, unchanged during the run), built inside the container from the same sources.

## words: 1.7x Rust in this VM only (2026-10-02, not fixed: looks like the VM)

bench/tern/words takes 0.195 s here against Rust+foldhash's 0.115 s, while on macOS on the
same machine Tern leads (0.115 s vs Rust's 0.155 s). Narrowed down with micro-programs, each
run in the VM and natively:

- The same generated C compiled with `-march=armv8.2-a`, `+rcpc`, `-mcpu=apple-m1` or
  `-mcpu=neoverse-n1` runs the same in the VM, so it isn't the Linux arm64 build flags.
- Split alone, a `{str: int}` map hit with the very key objects it holds (a pointer
  compare), and `{int: int}` maps: the same speed in the VM as natively.
- Every map lookup that compares key bytes (the lookup key is a different object, from a
  split or a copy) is 1.6-2.3x slower in the VM: it reads one of 20,000 small key strings,
  scattered over ~640 KB.
- Huge pages for the heap (`MADV_HUGEPAGE`) change nothing.

Docker Desktop's Linux guest uses 4 KB pages on hardware built around 16 KB pages; that the
same instructions slow down only for scattered small reads points there (Rust's keys sit in
a few places near the start of its text). Worth re-measuring on real Linux hardware
(Graviton, x86) before changing Tern's map layout for it.

## What the Linux runs found (and got fixed)

- **Transparent huge pages inflated Tern's memory.** With THP=always (Docker Desktop, RHEL),
  every worker's 64MB stack slot got a 2MB huge page. pingpong's RSS was 7.9 MB on Linux vs
  1.9 MB on macOS, and a 64-core server would carry ~128 MB of stack pages. Fixed in the
  runtime (`MADV_NOHUGEPAGE` on stacks): pingpong is now 2.0 MB here.
- **pingpong was 2x slower than tokio on Linux** (205 ms vs 95-117 ms). perf showed most of the
  time in the context switch, two per message (task -> scheduler -> task). Fixed by a direct
  task-to-task switch plus a compare-and-swap fix: 66 ms now, against tokio's 131 ms
  (multi-thread) and 72 ms (1 worker).
- **A lost wake-up at end of stream** (found by the test suite under load, not a benchmark):
  data and the peer's close can arrive in one epoll/kqueue event, and a reader that skipped
  its next read(2) waited forever. Fixed in the runtime; tests/run/net_eof.tn.
- **mpsc with many threads was a loss to Go** (the table below, 227 vs 198 ms). Fixed since by
  letting waiting tasks move between workers: 59 ms against Go's 184 in an A/B run
  (bench/async/results.md has the details).

## Summary

- Compute: the same picture as on macOS. Parallel tasks and fork-join tie with rayon; Rust is
  8% ahead on n-body; the sieve is 6% ahead of Rust's bit vector and 4x ahead of `Vec<bool>`
  (which pays for 192 MB of page faults in the VM); binary-trees is 1.46x ahead of Rust +
  mimalloc.
- Tasks: Tern wins spawn (36 ms vs 199 / 282), pingpong (66 ms; tokio 131, Go 139, tokio on one
  worker 72), timers, and memory per waiting task (24 MB vs tokio's 41 MB for 100k). **Go wins
  many-threaded mpsc** (198 vs 227 ms; tokio 434); on one thread Tern is fastest (57 ms).
- Web on one thread: Tern is first in every row, 1.4-2.4x axum's throughput and 25-70% less
  CPU per request. Tail latency: at equal offered load Tern's p99 is lower at 79k req/s
  (0.9 ms vs axum's 7.4 ms) and a little higher at 143k (1.9 vs 1.6 ms); near its own
  saturation Tern's tail grows faster (80% of max: p99 212 ms vs axum's 53 ms).
- 4 server threads (latency, below): inconclusive in this VM; see the note there.

## Compute

load average 3.0 on 4 cores; best and median of 5 interleaved runs

### tasks

| implementation                 |      best |    median |  vs Tern |  peak RAM | instructions |
|--------------------------------|----------:|----------:|---------:|----------:|-------------:|
| Tern  parallel for             |      61ms |      61ms |    1.00x |      16MB |            - |
| Tern  --portable (TLS heap)    |      61ms |      62ms |    1.01x |      16MB |            - |
| Go    goroutine per item       |     488ms |     520ms |    8.53x |      67MB |            - |
| Go    batched goroutines       |      90ms |      93ms |    1.52x |      17MB |            - |
| Rust  rayon par_iter           |      58ms |      61ms |    1.00x |      17MB |            - |
| Rust  std scoped threads       |      60ms |      61ms |    1.00x |      17MB |            - |

answer: 277182223

### fib

| implementation                 |      best |    median |  vs Tern |  peak RAM | instructions |
|--------------------------------|----------:|----------:|---------:|----------:|-------------:|
| Tern  nested parallel:         |     294ms |     295ms |    1.00x |       2MB |            - |
| Tern  --portable (TLS heap)    |     296ms |     297ms |    1.01x |       2MB |            - |
| Go    goroutine + WaitGroup    |     447ms |     456ms |    1.55x |      36MB |            - |
| Rust  rayon::join              |     291ms |     297ms |    1.01x |       2MB |            - |

answer: 701408733

### nbody

| implementation                 |      best |    median |  vs Tern |  peak RAM | instructions |
|--------------------------------|----------:|----------:|---------:|----------:|-------------:|
| Tern                           |    1164ms |    1173ms |    1.00x |       2MB |            - |
| Tern  --portable (TLS heap)    |    1183ms |    1201ms |    1.02x |       2MB |            - |
| Go                             |    2860ms |    2903ms |    2.47x |       2MB |            - |
| Rust                           |    1060ms |    1080ms |    0.92x |       1MB |            - |

answer: -0.16905990680657604

### sieve

| implementation                 |      best |    median |  vs Tern |  peak RAM | instructions |
|--------------------------------|----------:|----------:|---------:|----------:|-------------:|
| Tern                           |     688ms |     722ms |    1.00x |      25MB |            - |
| Tern  --portable (TLS heap)    |     675ms |     691ms |    0.96x |      25MB |            - |
| Go                             |    2818ms |    3059ms |    4.24x |     193MB |            - |
| Rust  Vec<bool>                |    2700ms |    2907ms |    4.03x |     192MB |            - |
| Rust  bit vector (Vec<u64>)    |     740ms |     766ms |    1.06x |      25MB |            - |

answer: 11078937

### trees

| implementation                 |      best |    median |  vs Tern |  peak RAM | instructions |
|--------------------------------|----------:|----------:|---------:|----------:|-------------:|
| Tern                           |     637ms |     644ms |    1.00x |      66MB |            - |
| Tern  --portable (TLS heap)    |     671ms |     678ms |    1.05x |      66MB |            - |
| Go                             |    2294ms |    2697ms |    4.19x |     162MB |            - |
| Rust  + mimalloc               |     936ms |     942ms |    1.46x |      98MB |            - |
| Rust  system malloc            |    1343ms |    1367ms |    2.12x |     172MB |            - |

answer: long lived tree of depth 21 check: 4194303

load average at the end: 3.0

## Tasks and channels

### spawn: spawn 1M tasks, join them all

| | best | median | peak memory |
|---|---:|---:|---:|
| Tern | **36 ms** | 36 ms | 85.9 MB |
| Rust tokio | 195 ms | 199 ms | 265.8 MB |
| Go | 276 ms | 282 ms | 180.1 MB |
| Tern, 1 thread | 135 ms | 138 ms | 93.8 MB |
| Rust tokio, 1 worker | 197 ms | 199 ms | 265.9 MB |
| Go, GOMAXPROCS=1 | 518 ms | 534 ms | 447.7 MB |

### pingpong: two tasks bounce a counter 1M times over two channels

| | best | median | peak memory |
|---|---:|---:|---:|
| Tern | 66 ms | 66 ms | 2.0 MB |
| Rust tokio | 130 ms | 131 ms | 2.4 MB |
| Go | 138 ms | 139 ms | 1.9 MB |
| Tern, 1 thread | **65 ms** | 66 ms | 2.0 MB |
| Rust tokio, 1 worker | 71 ms | 72 ms | 2.1 MB |
| Go, GOMAXPROCS=1 | 148 ms | 150 ms | 1.8 MB |

### mpsc: 8 producers x 1M messages into one channel (capacity 1024), one consumer

| | best | median | peak memory |
|---|---:|---:|---:|
| Tern | 221 ms | 227 ms | 2.2 MB |
| Rust tokio | 428 ms | 434 ms | 2.4 MB |
| Go | 188 ms | 198 ms | 2.0 MB |
| Tern, 1 thread | **57 ms** | 57 ms | 2.2 MB |
| Rust tokio, 1 worker | 189 ms | 190 ms | 2.1 MB |
| Go, GOMAXPROCS=1 | 139 ms | 140 ms | 1.8 MB |

### timers: 100k tasks each sleep 10ms

| | best | median | peak memory |
|---|---:|---:|---:|
| Tern | **18 ms** | 19 ms | 21.5 MB |
| Rust tokio | 39 ms | 43 ms | 41.1 MB |
| Go | 65 ms | 67 ms | 118.1 MB |
| Tern, 1 thread | 41 ms | 42 ms | 20.4 MB |
| Rust tokio, 1 worker | 35 ms | 37 ms | 41.1 MB |
| Go, GOMAXPROCS=1 | 138 ms | 143 ms | 220.5 MB |

### idle: 100k tasks all waiting at once (each sleeps 1s): memory per waiting task

| | best | median | peak memory |
|---|---:|---:|---:|
| Tern | **1012 ms** | 1025 ms | 24.2 MB |
| Rust tokio | 1033 ms | 1047 ms | 41.1 MB |
| Go | 1099 ms | 1107 ms | 274.2 MB |
| Tern, 1 thread | 1035 ms | 1040 ms | 21.1 MB |
| Rust tokio, 1 worker | 1032 ms | 1041 ms | 41.1 MB |
| Go, GOMAXPROCS=1 | 1140 ms | 1147 ms | 275.4 MB |

(load average at the end: 1.7; 4 cores)

## Web framework, 1 server thread

Server threads: 1; load generator: 3 procs, 128 connections, 3s per run, 3 interleaved rounds. Load average during the runs: min 3, median 4, max 5 (4-core machine, shared).

Each cell: best / median (median p99). Higher is better.

| scenario | Tern web | Rust axum | Go net/http |
|---|---:|---:|---:|
| plaintext | **505,245 / 487,633 req/s (613µs)** | 358,265 / 342,570 req/s (839µs) | 177,014 / 162,610 req/s (1.93ms) |
| json | **502,109 / 474,492 req/s (646µs)** | 351,074 / 348,791 req/s (735µs) | 161,085 / 153,452 req/s (2.10ms) |
| users/{id} | **431,048 / 398,176 req/s (846µs)** | 309,145 / 298,033 req/s (891µs) | 162,985 / 151,816 req/s (2.02ms) |
| middleware | **400,445 / 368,843 req/s (833µs)** | 154,218 / 152,479 req/s (1.60ms) | 137,753 / 129,150 req/s (2.44ms) |
| POST /echo | **391,277 / 353,215 req/s (879µs)** | 267,350 / 263,488 req/s (973µs) | 126,850 / 115,062 req/s (2.76ms) |
| ws echo | **525,672 / 495,300 msg/s (691µs)** | 340,369 / 340,120 msg/s (809µs) | 371,861 / 361,455 msg/s (1.01ms) |
| sse fan-out | **20,097,749 / 19,578,916 events/s** | 5,261,511 / 5,234,977 events/s | 609,639 / 589,353 events/s |

Server CPU time per request (user + system, median µs; lower is better). This is the efficiency measure when the load generator, not the server, is the limit.

| scenario | Tern web | Rust axum | Go net/http |
|---|---:|---:|---:|
| plaintext | **1.9** | 2.6 | 5.5 |
| json | **2.0** | 2.6 | 6.0 |
| users/{id} | **2.3** | 3.0 | 6.1 |
| middleware | **2.5** | 8.9 | 7.1 |
| POST /echo | **2.5** | 3.4 | 7.9 |
| ws echo | **1.9** | 2.7 | 2.5 |

| server | idle RSS | peak RSS under load | binary |
|---|---:|---:|---:|
| Tern web | 2.9 MB | 30.7 MB | 283 KB |
| Rust axum | 10.0 MB | 14.8 MB | 1.6 MB |
| Go net/http | 5.4 MB | 84.8 MB | 7.9 MB |

HTTP client: 64 concurrent tasks/goroutines, keep-alive pool, GET /plaintext on the Rust server (6 threads); client runtimes on 1 threads.

| client | best / median | CPU per request (median) | max RSS |
|---|---:|---:|---:|
| Tern roost.get | 447,448 / 443,437 req/s | 2.2 µs | 4.1 MB |
| Rust reqwest | 169,380 / 167,983 req/s | 5.9 µs | 5.5 MB |
| Go net/http | 133,775 / 126,372 req/s | 7.8 µs | 11.9 MB |

## Latency under load (open loop, 1 server thread)

GET /json, 1 server thread(s), 128 connections, 10s per run, median of 3 interleaved rounds. Load average during the runs: min 3, median 5, max 6 (4 cores, shared).

Max throughput (closed loop, median of 3): Tern web 441,811 req/s, Rust axum 291,151 req/s, Go net/http 158,921 req/s

### Offered load as a fraction of each server's own max

| server | offered | achieved req/s | p50 | p99 | p99.9 |
|---|---:|---:|---:|---:|---:|
| Tern web | 50% (220,906) | 219,949 | 45µs | 2.84ms | 7.87ms |
| Rust axum | 50% (145,576) | 145,397 | 44µs | 905µs | 6.85ms |
| Go net/http | 50% (79,461) | 79,365 | 85µs | 20.38ms | 31.61ms |
| Tern web | 80% (353,449) | 342,354 | 270µs | 212.00ms | 253.94ms |
| Rust axum | 80% (232,921) | 231,323 | 203µs | 52.93ms | 65.88ms |
| Go net/http | 80% (127,137) | 126,924 | 1.80ms | 119.65ms | 129.85ms |
| Tern web | 100% (441,811) | 371,363 | 851.68ms | 1.94s | 2.00s |
| Rust axum | 100% (291,151) | 272,671 | 272.96ms | 731.34ms | 757.25ms |
| Go net/http | 100% (158,921) | 141,150 | 589.49ms | 1.26s | 1.30s |
| Tern web | 120% (530,173) | 303,866 | 2.57s | 7.01s | 7.20s |
| Rust axum | 120% (349,381) | 274,298 | 1.19s | 2.64s | 2.68s |
| Go net/http | 120% (190,705) | 132,686 | 1.97s | 4.28s | 4.34s |

### Same offered load for all three

| server | offered | achieved req/s | p50 | p99 | p99.9 |
|---|---:|---:|---:|---:|---:|
| Tern web | 79,461 req/s | 78,912 | 48µs | 915µs | 8.46ms |
| Rust axum | 79,461 req/s | 79,300 | 50µs | 7.43ms | 22.85ms |
| Go net/http | 79,461 req/s | 79,387 | 65µs | 2.24ms | 10.87ms |
| Tern web | 143,029 req/s | 142,127 | 45µs | 1.90ms | 3.75ms |
| Rust axum | 143,029 req/s | 142,702 | 44µs | 1.61ms | 9.43ms |
| Go net/http | 143,029 req/s | 142,719 | 15.08ms | 130.40ms | 151.63ms |

## Latency under load, 4 server threads (Tern vs axum)

Measures RUNTIME's handler offload (a request is handed to another worker only when 2+ are
ready) and the fairness yield between pipelined connections. The container got 8 CPUs here
(`CPUS=8`), and the load generator 7 of them, so 11 busy threads share 8 CPUs.

GET /json, 4 server thread(s), 128 connections, 10s per run, median of 3 interleaved rounds. Load average during the runs: min 5, median 7, max 7 (8 cores, shared).

Max throughput (closed loop, median of 3): Tern web 778,849 req/s, Rust axum 510,355 req/s

### Offered load as a fraction of each server's own max

| server | offered | achieved req/s | p50 | p99 | p99.9 |
|---|---:|---:|---:|---:|---:|
| Tern web | 50% (389,425) | 384,714 | 85µs | 85.25ms | 119.55ms |
| Rust axum | 50% (255,178) | 253,160 | 76µs | 1.73ms | 6.14ms |
| Tern web | 80% (623,079) | 453,828 | 39.67ms | 3.55s | 3.64s |
| Rust axum | 80% (408,284) | 404,505 | 132µs | 4.47ms | 11.20ms |
| Tern web | 95% (739,907) | 338,343 | 2.23s | 11.38s | 11.61s |
| Rust axum | 95% (484,837) | 480,190 | 271µs | 30.22ms | 36.89ms |

**Read this table with care.** Tern's closed-loop max (779k req/s) is far above axum's (510k),
so "80% of its own max" asks the load generator for 623k req/s. With 11 busy threads on 8 CPUs
it can't send that on schedule, and the backlog it builds shows up as latency. So the 80% and
95% Tern rows measure the generator, not only the server. A separate check at the *same*
absolute rates (same container, one 5 s run each, not in the table) showed no consistent
Tern disadvantage: p99 at 150k / 255k / 390k req/s was 1.0 / 42 / 18 ms for Tern and 31 / 2.5
/ 77 ms for axum. That's noise from oversubscription, both ways. Rerunning on bare-metal Linux
with the generator on separate cores would settle it. The same measurement on macOS (14 real
cores, bench/web2/results.md) shows Tern and axum within noise of each other at 50/80/95%.
