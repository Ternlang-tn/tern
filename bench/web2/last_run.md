Server threads: 1; load generator: 8 procs, 128 connections, 3s per run, 3 interleaved rounds. Load average during the runs: min 9, median 15, max 28 (14-core machine, shared).

Each cell: best / median (median p99). Higher is better.

| scenario | Tern web | Rust axum | Go net/http |
|---|---:|---:|---:|
| plaintext | **163,315 / 162,118 req/s (920µs)** | 147,245 / 146,704 req/s (1.12ms) | 107,115 / 104,956 req/s (1.91ms) |
| json | **164,369 / 163,026 req/s (902µs)** | 146,468 / 145,846 req/s (1.03ms) | 103,616 / 102,940 req/s (1.94ms) |
| users/{id} | **159,044 / 158,614 req/s (909µs)** | 139,795 / 139,546 req/s (1.08ms) | 103,740 / 103,040 req/s (1.93ms) |
| middleware | **156,818 / 154,502 req/s (1.13ms)** | 93,560 / 92,887 req/s (2.19ms) | 84,431 / 82,902 req/s (2.38ms) |
| POST /echo | **156,050 / 155,922 req/s (991µs)** | 131,500 / 130,880 req/s (1.10ms) | 91,383 / 88,770 req/s (2.23ms) |
| ws echo | **163,203 / 163,139 msg/s (989µs)** | 144,415 / 144,131 msg/s (1.02ms) | 150,529 / 149,821 msg/s (1.45ms) |
| sse fan-out | **15,575,491 / 15,142,200 events/s** | 3,883,770 / 3,865,367 events/s | 393,947 / 371,345 events/s |

Server CPU time per request (user + system, median µs; lower is better). This is the efficiency measure when the load generator, not the server, is the limit.

| scenario | Tern web | Rust axum | Go net/http |
|---|---:|---:|---:|
| plaintext | **6.0** | 6.7 | 9.5 |
| json | **6.0** | 6.8 | 9.6 |
| users/{id} | **6.2** | 7.1 | 9.6 |
| middleware | **6.3** | 16.7 | 12.0 |
| POST /echo | **6.3** | 7.6 | 11.2 |
| ws echo | **6.0** | 6.9 | 6.6 |

| server | idle RSS | peak RSS under load | binary |
|---|---:|---:|---:|
| Tern web | 2.5 MB | 38.1 MB | 289 KB |
| Rust axum | 10.6 MB | 42.2 MB | 1.3 MB |
| Go net/http | 10.5 MB | 102.8 MB | 8.1 MB |

HTTP client: 64 concurrent tasks/goroutines, keep-alive pool, GET /plaintext on the Rust server (6 threads); client runtimes on 1 threads.

| client | best / median | CPU per request (median) | max RSS |
|---|---:|---:|---:|
| Tern http.get | 154,264 / 153,480 req/s | 6.4 µs | 3.3 MB |
| Rust reqwest | 107,501 / 107,400 req/s | 9.2 µs | 8.3 MB |
| Go net/http | 92,496 / 90,841 req/s | 11.0 µs | 18.8 MB |
