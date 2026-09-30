Server threads: 4; load generator: 8 procs, 128 connections, 3s per run, 1 interleaved rounds. Load average during the runs: min 15, median 18, max 25 (14-core machine, shared).

Each cell: best / median (median p99). Higher is better.

| scenario | Tern web | Rust axum | Go net/http |
|---|---:|---:|---:|
| plaintext | **168,554 / 168,554 req/s (1.18ms)** | 165,382 / 165,382 req/s (1.05ms) | 108,684 / 108,684 req/s (13.59ms) |
| json | 160,636 / 160,636 req/s (1.59ms) | **164,620 / 164,620 req/s (1.10ms)** | 92,691 / 92,691 req/s (12.94ms) |
| users/{id} | 162,401 / 162,401 req/s (929µs) | **164,766 / 164,766 req/s (1.15ms)** | 125,129 / 125,129 req/s (5.01ms) |
| middleware | **163,877 / 163,877 req/s (924µs)** | 139,312 / 139,312 req/s (2.82ms) | 142,327 / 142,327 req/s (3.34ms) |
| POST /echo | **163,649 / 163,649 req/s (1.17ms)** | 117,777 / 117,777 req/s (8.49ms) | 90,999 / 90,999 req/s (8.41ms) |
| ws echo | **164,342 / 164,342 msg/s (964µs)** | 139,534 / 139,534 msg/s (4.03ms) | 155,553 / 155,553 msg/s (2.27ms) |
| sse fan-out | **11,715,455 / 11,715,455 events/s** | 5,376,647 / 5,376,647 events/s | 338,174 / 338,174 events/s |

Server CPU time per request (user + system, median µs; lower is better). This is the efficiency measure when the load generator, not the server, is the limit.

| scenario | Tern web | Rust axum | Go net/http |
|---|---:|---:|---:|
| plaintext | 16.5 | 20.1 | **15.4** |
| json | **17.2** | 20.3 | 17.5 |
| users/{id} | **18.2** | 20.3 | 18.4 |
| middleware | **18.1** | 19.4 | 23.0 |
| POST /echo | 18.1 | **11.3** | 19.8 |
| ws echo | 16.8 | **9.0** | 18.2 |

| server | idle RSS | peak RSS under load | binary |
|---|---:|---:|---:|
| Tern web | 3.1 MB | 42.2 MB | 265 KB |
| Rust axum | 10.3 MB | 29.0 MB | 1.3 MB |
| Go net/http | 11.1 MB | 22.8 MB | 8.1 MB |

HTTP client: 64 concurrent tasks/goroutines, keep-alive pool, GET /plaintext on the Rust server (6 threads); client runtimes on 4 threads.

| client | best / median | CPU per request (median) | max RSS |
|---|---:|---:|---:|
| Tern roost.get | 162,978 / 162,978 req/s | 17.1 µs | 5.0 MB |
| Rust reqwest | 159,650 / 159,650 req/s | 22.3 µs | 8.6 MB |
| Go net/http | 141,868 / 141,868 req/s | 22.8 µs | 19.5 MB |
