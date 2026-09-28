# Standard-library benchmarks

`python3 bench/std/run.py [crypto tlsclient pg]`: Tern vs Go vs Rust, Apple M-series (14 cores),
macOS, 2026-09-28. Machine load average 10-14 from other builds during every run, so
numbers are the best of interleaved runs; relative order was stable across runs.

## crypto (one thread)

| | Tern | Go | Rust |
|---|---|---|---|
| SHA-256, 64 MiB | 1937 MB/s | 2042 MB/s | 1930 MB/s (`sha2` + asm) |
| HMAC-SHA256 of 64 bytes | 140 ns | 416 ns | 140 ns |
| Argon2id m=19 MiB t=2 p=1 | 20.7 ms | 40.5 ms | 21.6 ms |
| PBKDF2-SHA256, 600k iterations | 38.1 ms | 68.2 ms | 47.2 ms |

Go wins SHA-256 bulk throughput by ~5% (its arm64 assembly); the rest is a tie with Rust or a Tern win.

## TLS client (one client thread; a Go HTTPS server on the same machine, TLS 1.3, ECDSA P-256)

| | Tern (OpenSSL 3) | Go net/http | Rust reqwest + rustls |
|---|---|---|---|
| new connection per request | 2456 req/s | 1322 req/s | 2192 req/s |
| keep-alive, sequential | 38427 req/s | 26957 req/s | 20171 req/s |
| 50 concurrent keep-alive clients | 109300 req/s | 69976 req/s | 63180 req/s |

Tern and rustls resume sessions on new connections; Go's client doesn't by default.
Executable size of a minimal https GET: Tern 4.78 MB (4.20 stripped; 240 KB with
TERN_OPENSSL_DYNAMIC=1), Go 5.36 MB stripped, Rust 1.52 MB (opt-level=z, LTO, stripped).

## PostgreSQL client (16 connections, 256 tasks, one client thread; PostgreSQL 17 on the same machine)

Method: bench/std/{tern,go}/pg.* and rust/src/bin/pg{,_tp}.rs against the `world` table
(pg_setup.sql). Every client runs 256 tasks / goroutines / tokio tasks on one thread
(TERN_ASYNC_THREADS=1, GOMAXPROCS=1, tokio current_thread with spawned tasks) over a pool of
16 connections with prepared statements. 3 interleaved rounds; load average 14.2 at the
start and 13.1 at the end (other workstreams' builds). Client CPU is user+sys of the client
process per SQL statement (best round).

| req/s (best / median of 3) | Tern pg | Rust tokio-postgres + deadpool | Go pgx (pgxpool) | Rust sqlx (PgPool) |
|---|---|---|---|---|
| single query | 165,732 / 163,719 | 153,343 / 150,400 | 131,983 / 126,430 | 50,958 / 50,193 |
| 20 queries | 8,132 / 8,124 | 7,527 / 7,511 | 6,402 / 6,383 | 2,518 / 2,507 |
| 20 queries + 20 updates | 3,424 / 3,377 | 3,069 / 2,910 | 2,917 / 2,891 | 1,234 / 1,215 |
| client CPU per statement | 6.2 us | 6.7 us | 7.9 us | 19.8 us |

PostgreSQL itself is close to the limit in the 20-query rows (~160K statements/s, the same
rate as single queries), so there the client comparison is mostly the CPU-per-statement row;
sqlx is bound by its one client thread.
