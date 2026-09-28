Server threads: 4; load generator: 8 procs, 128 connections, 3s per run, 3 interleaved rounds. Load average during the runs: min 7, median 19, max 30 (14-core machine, shared).

Each cell: best / median (median p99). Higher is better.

| scenario | Tern web | Rust axum | Go net/http |
|---|---:|---:|---:|
| plaintext | **166,962 / 164,798 req/s (903µs)** | 163,276 / 163,014 req/s (1.13ms) | 161,313 / 159,897 req/s (1.69ms) |
| json | **168,507 / 164,288 req/s (1.03ms)** | 163,230 / 163,222 req/s (976µs) | 160,811 / 159,648 req/s (1.67ms) |
| users/{id} | **166,765 / 164,297 req/s (935µs)** | 163,458 / 161,583 req/s (1.04ms) | 160,668 / 158,526 req/s (1.72ms) |
| middleware | **166,904 / 164,951 req/s (972µs)** | 163,108 / 156,342 req/s (1.96ms) | 160,084 / 153,992 req/s (2.23ms) |
| POST /echo | **168,575 / 165,527 req/s (1.00ms)** | 164,446 / 161,487 req/s (1.04ms) | 159,183 / 155,043 req/s (2.02ms) |
| ws echo | **165,172 / 164,934 msg/s (928µs)** | 162,913 / 159,692 msg/s (1.02ms) | 173,235 / 159,616 msg/s (1.26ms) |
| sse fan-out | **13,643,418 / 13,338,770 events/s** | 12,803,685 / 12,066,855 events/s | 358,759 / 356,290 events/s |

Server CPU time per request (user + system, median µs; lower is better). This is the efficiency measure when the load generator, not the server, is the limit.

| scenario | Tern web | Rust axum | Go net/http |
|---|---:|---:|---:|
| plaintext | **18.0** | 20.6 | 23.1 |
| json | **18.3** | 21.0 | 23.6 |
| users/{id} | **18.3** | 21.3 | 23.6 |
| middleware | 18.6 | **18.4** | 24.6 |
| POST /echo | **17.6** | 22.4 | 24.2 |
| ws echo | **18.2** | 21.0 | 21.2 |

| server | idle RSS | peak RSS under load | binary |
|---|---:|---:|---:|
| Tern web | 2.9 MB | 38.8 MB | 192 KB |
| Rust axum | 10.3 MB | 41.7 MB | 1.3 MB |
| Go net/http | 10.8 MB | 99.5 MB | 8.1 MB |

HTTP client: 64 concurrent tasks/goroutines, keep-alive pool, GET /plaintext on the Rust server (6 threads); client runtimes on 4 threads.

| client | best / median | CPU per request (median) | max RSS |
|---|---:|---:|---:|
| Tern web.get | 172,931 / 170,766 req/s | 19.2 µs | 9.4 MB |
| Rust reqwest | 165,102 / 157,841 req/s | 22.7 µs | 8.5 MB |
| Go net/http | 164,063 / 155,637 req/s | 23.5 µs | 19.6 MB |
