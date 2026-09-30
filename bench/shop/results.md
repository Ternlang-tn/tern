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
