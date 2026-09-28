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

## Redis client (one client thread, 256 tasks; Redis 8 on the same machine)

Method: bench/std/tern/redis.tn, rust/src/bin/redis.rs (redis-rs 0.27, 16 MultiplexedConnections,
tokio current_thread with spawned tasks), go/redis_rueidis.go (rueidis, auto-pipelining),
go/redis.go (go-redis v9, pool of 16), GOMAXPROCS=1 / TERN_ASYNC_THREADS=1. setget: SET then GET
of a random key per request; pipeline10: batches of 10 INCRs through each client's explicit
pipeline API. 3 interleaved rounds; load average 8.5 at the start and at the end. Client CPU
is user+sys per operation over the whole run (best round).

| ops/s (best / median of 3) | Tern redis | Rust redis-rs | Go rueidis | Go go-redis |
|---|---|---|---|---|
| SET + GET | 900,433 / 890,600 | 1,031,844 / 955,780 | 533,633 / 493,913 | 89,866 / 89,131 |
| batches of 10 INCRs | 3,207,679 / 3,170,162 | 2,990,796 / 2,979,265 | 2,638,594 / 2,527,540 | 715,291 / 673,699 |
| client CPU per operation | 473 ns | 384 ns | 831 ns | 3,234 ns |

Tern's connections pipeline automatically with no helper tasks (runtime/net.h): each call
parks once and is woken once, and the flusher yields once per batch. The single Redis
server thread is close to its limit at ~1M SET/GET per second, so there the CPU row is the
client comparison. go-redis doesn't pipeline across goroutines, so on one thread its 256
goroutines wait on 16 connections' round trips.
