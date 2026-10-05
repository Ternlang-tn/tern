Server threads: 1; load generator: 8 procs, 128 connections, 3s per run, 3 interleaved rounds. Load average during the runs: min 6, median 7, max 18 (14-core machine, shared).

Each cell: best / median (median p99). Higher is better.

| scenario | Tern web | Rust axum | Go net/http |
|---|---:|---:|---:|
| plaintext | **171,586 / 168,830 req/s (946µs)** | 153,695 / 149,233 req/s (1.04ms) | 117,418 / 114,816 req/s (1.85ms) |
| json | **172,868 / 170,721 req/s (858µs)** | 150,084 / 147,055 req/s (1.18ms) | 114,957 / 106,957 req/s (1.93ms) |
| users/{id} | **169,892 / 168,064 req/s (882µs)** | 142,688 / 142,142 req/s (1.07ms) | 108,895 / 103,568 req/s (2.20ms) |
| middleware | **166,996 / 163,022 req/s (894µs)** | 99,967 / 85,868 req/s (7.32ms) | 96,923 / 96,889 req/s (2.26ms) |
| POST /echo | **166,379 / 164,270 req/s (887µs)** | 139,648 / 132,982 req/s (1.47ms) | 101,078 / 94,114 req/s (2.19ms) |
| ws echo | **171,748 / 169,751 msg/s (889µs)** | 149,547 / 148,730 msg/s (1.06ms) | 156,955 / 151,603 msg/s (1.45ms) |
| sse fan-out | **13,687,605 / 13,559,772 events/s** | 3,993,117 / 3,520,824 events/s | 529,244 / 506,170 events/s |

Server CPU time per request (user + system, median µs; lower is better). This is the efficiency measure when the load generator, not the server, is the limit.

| scenario | Tern web | Rust axum | Go net/http |
|---|---:|---:|---:|
| plaintext | **5.8** | 6.6 | 8.7 |
| json | **5.8** | 6.7 | 9.3 |
| users/{id} | **5.9** | 7.0 | 9.5 |
| middleware | **6.1** | 15.5 | 10.3 |
| POST /echo | **6.1** | 7.4 | 10.6 |
| ws echo | **5.8** | 6.7 | 6.6 |

| server | idle RSS | peak RSS under load | binary |
|---|---:|---:|---:|
| Tern web | 2.4 MB | 39.0 MB | 254 KB |
| Rust axum | 10.6 MB | 43.7 MB | 1.3 MB |
| Go net/http | 10.5 MB | 102.4 MB | 8.1 MB |

HTTP client: 64 concurrent tasks/goroutines, keep-alive pool, GET /plaintext on the Rust server (6 threads); client runtimes on 1 threads.

| client | best / median | CPU per request (median) | max RSS |
|---|---:|---:|---:|
| Tern http.get | 170,854 / 167,129 req/s | 5.9 µs | 3.3 MB |
| Rust reqwest | 128,660 / 121,139 req/s | 8.2 µs | 8.1 MB |
| Go net/http | 107,320 / 98,110 req/s | 10.1 µs | 17.2 MB |
