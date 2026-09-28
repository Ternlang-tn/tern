# App benchmark: JSON + SQLite (Apple M4 Pro; 128 keep-alive connections, 5s per route)

Tern wraps the reads of each request in one read transaction automatically. The
"manual transaction" row shows Rust doing the same by hand, so **that row is the fair Rust
comparison**: with it, Rust is within 1-2% of Tern on json and db (noise on this machine) and
7% (8 threads) to 15% (2 threads) behind on queries?n=20. Plain Rust and Go take a transaction per
query (the default in rusqlite and database/sql); the 3-10x gap on queries?n=20 is that
per-query locking, not the language. Go could do the same with an explicit `db.BeginTx`.

Binary sizes aren't like-for-like for Go: mattn/go-sqlite3 compiles the SQLite amalgamation
into the binary (cgo), so several MB of Go's 11.2 MB is SQLite. Tern and Rust (rusqlite without the
`bundled` feature) link the system's libsqlite3.dylib. Idle RAM is comparable; Go's includes its
runtime and GC heap.

## 8 server threads, load generator on 6 cores
| server | json | db | queries?n=20 | idle RAM | RAM under load | binary |
|---|---:|---:|---:|---:|---:|---:|
| Tern | 162,757 req/s (p99 889.834µs) | 161,216 req/s (p99 1.361166ms) | 162,307 req/s (p99 1.051875ms) | 2.5 MB | 10.1 MB | 70 KB |
| Go | 152,164 req/s (p99 1.927666ms) | 150,236 req/s (p99 3.126916ms) | 15,777 req/s (p99 12.204125ms) | 11.7 MB | 28.5 MB | 11.2 MB |
| Rust axum | 161,074 req/s (p99 954.75µs) | 158,022 req/s (p99 1.284833ms) | 46,693 req/s (p99 5.542542ms) | 2.1 MB | 12.0 MB | 857 KB |
| Rust axum + manual transaction | 161,813 req/s (p99 956.292µs) | 159,576 req/s (p99 1.025208ms) | 151,138 req/s (p99 3.066833ms) | 2.0 MB | 11.9 MB | 857 KB |

## 2 server threads, load generator on 10 cores (server-bound)
| server | json | db | queries?n=20 | idle RAM | RAM under load | binary |
|---|---:|---:|---:|---:|---:|---:|
| Tern | 180,517 req/s (p99 992.042µs) | 156,204 req/s (p99 1.027833ms) | 103,919 req/s (p99 1.65625ms) | 2.3 MB | 5.1 MB | 70 KB |
| Go | 159,578 req/s (p99 1.456709ms) | 114,109 req/s (p99 2.020291ms) | 17,214 req/s (p99 11.879667ms) | 11.5 MB | 20.1 MB | 11.2 MB |
| Rust axum | 176,622 req/s (p99 1.099209ms) | 142,488 req/s (p99 1.964958ms) | 26,937 req/s (p99 7.571333ms) | 1.9 MB | 8.9 MB | 857 KB |
| Rust axum + manual transaction | 175,944 req/s (p99 1.107166ms) | 143,784 req/s (p99 1.4155ms) | 88,297 req/s (p99 2.289334ms) | 1.9 MB | 9.1 MB | 857 KB |
