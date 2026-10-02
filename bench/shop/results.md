# shop: the same web service in Tern, Rust and Go

**Summary.** At saturation Rust serves ~10% more requests (83K vs 75.7K req/s; Go 63.6K)
with a lower median, while Tern has the lowest p99 (2.07 ms vs 2.99 / 4.08), the least memory
(94 MB vs 120 MB / 770+ MB) and a 0.47 MB binary (vs 3.75 / 24.6 MB). At an equal 15K req/s,
Tern has the lowest p99 on every endpoint (all requests 0.54 ms vs Rust 1.10 / Go 1.58;
login 13.1 vs 15.6 / 21.8 ms). Losses: maximum throughput and median latency (Rust), and
login latency under overload (Tern 118-167 ms p99 vs Rust 52 / Go 35), where 4 hashing threads queue.

`examples/shop` (Tern) and its ports `bench/shop/rust` and `bench/shop/go`: a JSON API with
signup / login (Argon2id, JWT), a product catalog in PostgreSQL cached in Redis, orders in a
transaction, a Redis login limiter, validation, Prometheus metrics, static files, structured
logs and graceful shutdown. Same endpoints, SQL, cache TTLs, validation messages and Argon2
cost (19 MiB, t=2, p=1) in all three.

| | Tern | Rust | Go |
|---|---|---|---|
| stack | web, pg, redis, auth, crypto, log | axum 0.8, tokio-postgres + deadpool, redis-rs, jsonwebtoken, argon2, metrics-exporter-prometheus, tracing | net/http, pgx (pgxpool), rueidis, golang-jwt, x/crypto/argon2, client_golang, slog |
| source lines (service) | 271 | 255 | 449 |
| stripped binary | 0.47 MB | 3.75 MB | 24.6 MB |

Setup (2026-09-28, Apple M-series, 14 cores, macOS; PostgreSQL 17 and Redis 8 on the same
machine; other sessions kept the load average at 12-22): each server gets 8 threads in all
(Tern and Rust: 4 request threads + at most 4 blocking threads, where Argon2 runs; Go:
GOMAXPROCS=8, its goroutines hash inline), a 16-connection database pool, its own database
and Redis db, and logs at warn level. `load/load.go` first signs up and logs in 200 users,
then sends 60% product lookups, 20% catalog pages, 10% orders, 9.5% order history and 0.5%
logins. Memory and CPU are measured in the timed phase only.

## Update 2026-10-02: re-run, and why Rust's login p99 was lower at saturation

Same setup and load, load average 4 at the start (22 by the end of the closed-loop run).

**Maximum throughput** (closed loop, 64 connections, 3 rounds x 20 s): a tie within the
round-to-round spread. Rounds: Tern 76,172 / 75,801 / 71,638 req/s (median 75.8K), Rust
78,121 / 72,050 / 74,571 (median 74.6K), Go 63,474 / 61,004 / 57,912. Best-round p50 0.55
vs 0.54 ms, p99 3.31 vs 3.43 ms (Go 4.56), CPU per 1,000 requests 45.7 vs 46.8 ms (Go 80.5),
peak RSS 101.7 vs 100.5 MB (Go 772). At this point Tern's server uses ~3.1 of its 4 request
cores: the machine (load generator, PostgreSQL's 16 backends, Redis) sets the ceiling.

**At an equal 15,000 req/s** (open loop, best of 3), Tern is lowest on every latency row:

| | Tern | Rust | Go |
|---|---|---|---|
| p50 | **0.13 ms** | 0.14 ms | 0.16 ms |
| p99 | **0.83 ms** | 1.77 ms | 2.17 ms |
| p99.9 | **12.4 ms** | 13.6 ms | 21.5 ms |
| product / page / order / orders p99 | **0.51 / 0.47 / 0.95 / 0.33 ms** | 1.12 / 0.98 / 1.89 / 0.59 | 1.39 / 1.24 / 2.35 / 1.06 |
| login p99 | **15.1 ms** | 18.2 ms | 28.1 ms |
| CPU per 1,000 requests | **89 ms** | 92 ms | 161 ms |
| peak RSS | 99.6 MB | **91.2 MB** | 717 MB |

**Then the memory gap closed** (same day): a `vmmap` of the Tern server at 15K req/s showed
76 MB of Argon2 buffers (system malloc keeps freed ones resident; the same in Rust) and
19.5 MB of Tern's own heap, of which 18.3 MB were small-block slabs holding ~0.1 MB of live
blocks: each thread's first block of a size class linked (so touched) a whole 64 KB slab.
Slabs are now carved 4 KB at a time (runtime/memory.h): the heap is 6.2 MB resident there.
Re-run at 15,000 req/s (best of 3, load average 8): Tern leads every row.

| | Tern | Rust | Go |
|---|---|---|---|
| p50 / p99 / p99.9 | **0.12 / 0.48 / 11.5 ms** | 0.13 / 0.56 / 12.5 | 0.14 / 1.00 / 19.4 |
| product / page / order / orders p99 | **0.31 / 0.24 / 0.56 / 0.19 ms** | 0.38 / 0.30 / 0.67 / 0.23 | 0.65 / 0.65 / 1.12 / 0.56 |
| login p99 | **12.9 ms** | 15.0 ms | 21.5 ms |
| CPU per 1,000 requests | **82.1 ms** | 85.9 ms | 147.5 ms |
| peak RSS | **87.9 MB** (was 99.6) | 96.0 MB | 770 MB |
| stripped binary | **0.54 MB** | 3.57 MB | 23.5 MB |

**Login p99 at saturation** (Tern 143 ms, Rust 46, Go 31): the login limiter lets each of the
200 users through 10 times a minute, so ~2,000 logins arrive in the first ~7 s, as fast as
4 hashing threads can serve them (~300/s); everything else is a 429. Timing the blocking pool
in both servers (scratch builds): the hash itself runs 12.9 ms in Tern and 14.2 ms in Rust,
and handing the result back takes ~0 in both, but Tern keeps a median of 26 hashes queued
(86 ms wait) and Rust 4 (17 ms). The Rust port holds its database pool connection across
the hash (`db` lives to the end of `login`), so at most 16 logins (minus every other request
needing a connection) can be in flight, and the rest of the server slows down with them.
With the connection returned before hashing, as the Tern port does, Rust's login p99 is
167-203 ms with 24-27 queued: the same as Tern's. Tern hashes faster (also 4 threads in
parallel: ~340 vs ~300 verifies/s), so this is queueing at overload, not a slower hash.

## Maximum throughput (closed loop: 64 connections, 3 rounds x 20 s)

| | Tern | Rust | Go |
|---|---|---|---|
| requests/s (best / median) | 75,696 / 75,430 | 83,282 / 81,997 | 63,591 / 62,402 |
| p50 | 0.61 ms | 0.54 ms | 0.73 ms |
| p99 | 2.07 ms | 2.99 ms | 4.08 ms |
| p99.9 | 13.8 ms | 14.3 ms | 23.5 ms |
| server CPU per 1,000 requests | 46-49 ms | 45-51 ms | 85-86 ms |
| peak memory (RSS) | 94-101 MB | 120-125 MB | 770-930 MB |

Rust serves ~10% more requests at saturation, with a slightly lower median latency; Tern
has the lower tail latency and memory. At saturation, 0.5% logins exceed what 4 hashing
threads can do (each login is ~20 ms of Argon2), so login latency there measures queueing
(Tern 118-167 ms p99, Rust 52 ms, Go 35 ms: Go hashes on all 8 Ps).

## Latency at equal load (open loop: 15,000 requests/s for each, 20 s)

Requests are sent on a fixed schedule whether or not earlier ones finished, and latency is
measured from when each was due (no coordinated omission).

| p99 | Tern | Rust | Go |
|---|---|---|---|
| all requests | 0.54 ms | 1.10 ms | 1.58 ms |
| product by id | 0.34 ms | 0.50 ms | 0.86 ms |
| catalog page | 0.27 ms | 0.46 ms | 0.82 ms |
| place order (transaction) | 0.61 ms | 1.06 ms | 1.91 ms |
| order history | 0.21 ms | 0.37 ms | 0.78 ms |
| login (Argon2) | 13.1 ms | 15.6 ms | 21.8 ms |
| median, all requests | 0.13 ms | 0.14 ms | 0.15 ms |
| peak memory (RSS) | 92 MB | 99 MB | 772 MB |

Reproduce with `bin/tern run bench/shop/run.tn -- 20 3` (closed loop) and
`SHOP_RATE=15000 bin/tern run bench/shop/run.tn -- 20 1` (open loop); it needs the three
databases `shop_tern`, `shop_rust` and `shop_go` (the numbers above came from the Python
driver that run.tn replaced, with the same method).
