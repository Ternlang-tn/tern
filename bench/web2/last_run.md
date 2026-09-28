Server threads: 1; load generator: 8 procs, 128 connections, 1s per run, 1 interleaved rounds. Load average during the runs: min 8, median 8, max 9 (14-core machine, shared).

Each cell: best / median (median p99). Higher is better.

| scenario | Tern web | Rust axum | Go net/http |
|---|---:|---:|---:|
| plaintext | **159,357 / 159,357 req/s (1.35ms)** | 140,383 / 140,383 req/s (1.41ms) | 102,873 / 102,873 req/s (2.46ms) |
| json | **162,902 / 162,902 req/s (908µs)** | 143,453 / 143,453 req/s (1.01ms) | 103,627 / 103,627 req/s (2.15ms) |
| users/{id} | **156,966 / 156,966 req/s (1.05ms)** | 137,924 / 137,924 req/s (1.04ms) | 107,213 / 107,213 req/s (1.89ms) |
| middleware | **151,704 / 151,704 req/s (952µs)** | 94,888 / 94,888 req/s (1.61ms) | 95,692 / 95,692 req/s (2.14ms) |
| POST /echo | **154,660 / 154,660 req/s (929µs)** | 126,058 / 126,058 req/s (1.58ms) | 94,351 / 94,351 req/s (2.16ms) |
| ws echo | **163,805 / 163,805 msg/s (1.10ms)** | 136,510 / 136,510 msg/s (1.27ms) | 147,909 / 147,909 msg/s (1.47ms) |
| sse fan-out | **15,222,144 / 15,222,144 events/s** | 3,593,896 / 3,593,896 events/s | 373,264 / 373,264 events/s |

Server CPU time per request (user + system, median µs; lower is better). This is the efficiency measure when the load generator, not the server, is the limit.

| scenario | Tern web | Rust axum | Go net/http |
|---|---:|---:|---:|
| plaintext | **6.1** | 7.0 | 9.5 |
| json | **6.1** | 7.0 | 9.5 |
| users/{id} | **6.3** | 7.3 | 9.3 |
| middleware | **6.5** | 15.7 | 10.5 |
| POST /echo | **6.4** | 7.8 | 10.6 |
| ws echo | **5.9** | 7.3 | 6.8 |

| server | idle RSS | peak RSS under load | binary |
|---|---:|---:|---:|
| Tern web | 3.0 MB | 45.3 MB | 319 KB |
| Rust axum | 10.3 MB | 50.6 MB | 1.3 MB |
| Go net/http | 10.7 MB | 85.5 MB | 8.1 MB |

HTTP client: 64 concurrent tasks/goroutines, keep-alive pool, GET /plaintext on the Rust server (6 threads); client runtimes on 1 threads.

| client | best / median | CPU per request (median) | max RSS |
|---|---:|---:|---:|
| Tern web.get | 97,383 / 97,383 req/s | 6.8 µs | 3.9 MB |
| Rust reqwest | 79,726 / 79,726 req/s | 10.5 µs | 7.7 MB |
| Go net/http | 48,216 / 48,216 req/s | 14.3 µs | 17.4 MB |
