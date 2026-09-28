# bench/web2: Tern `web` vs Rust axum vs Go net/http

The same app in three languages (`tern/server.tn`, `rust/src/bin/server.rs`, `go/server/main.go`),
driven by one Go load generator (`load/`), plus each language's HTTP client against one fixed
server (`tern/client.tn`, `rust/src/bin/client.rs`, `go/client/main.go`). Run with
`python3 bench/web2/run.py` (it builds everything; `THREADS=1` or `THREADS=4` sets the server threads).

- **Tern**: `std/web.tn` on the task runtime (a task per connection, C parser and route trie).
- **Rust**: axum 0.8 + tokio (multi-thread runtime), tower-http CORS and request-id layers,
  a `from_fn` logging middleware writing through `tracing` + `tracing-appender` (non-blocking),
  axum's WebSocket support (tokio-tungstenite), `Sse` over a `tokio::sync::broadcast` channel,
  reqwest 0.12 for the client. Release build, LTO fat, codegen-units 1, panic=abort.
- **Go** 1.25: `net/http` with Go 1.22 route patterns, hand-written middleware (the usual
  `func(http.Handler) http.Handler`), gorilla/websocket, SSE with a buffered channel per
  subscriber and `Flush` per event, `net/http` client with a 64-connection pool.

Machine: Apple M4 Pro, 14 cores, shared with other jobs (load averages below). The load
generator gets 8 cores; the servers get `THREADS` threads (`TERN_ASYNC_THREADS`, tokio
`worker_threads`, `GOMAXPROCS`). Servers are interleaved round by round, 3 rounds, 3 s per run,
128 keep-alive connections; each cell is best / median of the 3 runs, with the median p99.
Server stderr (the request logs) goes to /dev/null. SSE fan-out: 50 subscribers, then one
`POST /publish?n=50000`, timed until every subscriber has all 50,000 events.

## 1 server thread (the server is the bottleneck: the comparison that matters)

Each cell: best / median (median p99). Higher is better.

| scenario | Tern web | Rust axum | Go net/http |
|---|---:|---:|---:|
| plaintext | **163,255 / 162,827 req/s (967µs)** | 148,943 / 147,011 req/s (1.01ms) | 118,569 / 118,478 req/s (1.81ms) |
| json | **164,619 / 163,904 req/s (878µs)** | 146,208 / 144,597 req/s (1.03ms) | 118,922 / 116,668 req/s (1.85ms) |
| users/{id} | **162,006 / 161,442 req/s (898µs)** | 141,963 / 140,486 req/s (1.03ms) | 116,007 / 114,117 req/s (1.91ms) |
| middleware | **157,081 / 156,199 req/s (912µs)** | 104,364 / 100,509 req/s (1.57ms) | 101,261 / 98,227 req/s (2.29ms) |
| POST /echo | **156,512 / 156,412 req/s (923µs)** | 135,682 / 135,263 req/s (1.07ms) | 104,151 / 98,603 req/s (2.28ms) |
| ws echo | **169,762 / 169,540 msg/s (850µs)** | 148,869 / 148,620 msg/s (1.01ms) | 154,094 / 151,074 msg/s (1.46ms) |
| sse fan-out | **15,045,173 / 13,605,726 events/s** | 3,751,028 / 3,639,028 events/s | 553,164 / 409,738 events/s |

Server CPU time per request (user + system, median µs; lower is better). This is the efficiency measure when the load generator, not the server, is the limit.

| scenario | Tern web | Rust axum | Go net/http |
|---|---:|---:|---:|
| plaintext | **6.1** | 6.8 | 8.4 |
| json | **6.1** | 6.9 | 8.6 |
| users/{id} | **6.2** | 7.1 | 8.6 |
| middleware | **6.4** | 15.1 | 10.0 |
| POST /echo | **6.4** | 7.4 | 9.8 |
| ws echo | **5.9** | 6.7 | 6.6 |

| server | idle RSS | peak RSS under load | binary |
|---|---:|---:|---:|
| Tern web | 2.9 MB | 36.8 MB | 192 KB |
| Rust axum | 10.3 MB | 43.1 MB | 1.3 MB |
| Go net/http | 10.3 MB | 100.4 MB | 8.1 MB |

HTTP client: 64 concurrent tasks/goroutines, keep-alive pool, GET /plaintext on the Rust server (6 threads); client runtimes on 1 threads.

| client | best / median | CPU per request (median) | max RSS |
|---|---:|---:|---:|
| Tern web.get | 159,801 / 155,004 req/s | 6.4 µs | 3.9 MB |
| Rust reqwest | 129,853 / 102,616 req/s | 9.6 µs | 8.0 MB |
| Go net/http | 108,402 / 90,728 req/s | 10.9 µs | 17.3 MB |

## 4 server threads (the load generator is the bottleneck)

With 4 server threads every server can answer faster than 8 load-generator cores can ask,
so throughput converges near 160-170k req/s. The CPU-per-request table is the meaningful one here.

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

## Reading the results

**Where Tern wins, and why**
- Syscalls are the floor. `sample` on the 1-thread server shows ~90% of its time in `read`
  and `writev` (one of each per request, the minimum for request/response over keep-alive),
  a little in `kevent64`, and very little in Tern code. The connection task reads into its own
  buffer, parses in place, skips the `read()` that would only return EAGAIN after a short read,
  and writes each batch of (pipelined) responses with a single `writev`.
- Middleware is composed into closures once, at startup, and the Request/Response values are
  small copy-on-write structs (header lines stay one string until something asks for a header).
  Rust's middleware stack costs 2x the CPU of its bare route (15 µs vs 7 µs per request on one
  thread); Tern's costs 5%.
- WebSockets and event streams run from the top of the connection's task (not inside the HTTP
  handler call), so a parked socket session is a few hundred bytes of saved stack.
- SSE fan-out: `out.forward(ch)` writes every event already waiting in the subscriber's channel
  with one `write`. hyper does the same thing implicitly (it flushes after draining the ready
  stream items), which is why axum is fast too; Go flushes once per event, the idiomatic way.
- Memory: 2.9 MB idle vs ~10 MB, a 192 KB binary vs 1.3 MB / 8.1 MB, and a client that peaks
  at 4-9 MB.

**Where Tern doesn't win, or the comparison needs a caveat**
- At 4 threads the servers are within a few percent of each other (load-generator bound); a
  couple of secondary cells go to Rust in some runs (the json p99 in the last run, 1.03 ms vs
  0.98 ms; the middleware CPU/request in the last run, 18.6 vs 18.4 µs, although earlier runs
  had Rust at 24-25 µs there). Run-to-run noise on this shared machine is about ±5%.
- The Tern client's peak RSS at 4 threads was 9.4 MB in the last run vs reqwest's 8.5 MB
  (5.0-5.1 MB in the two earlier runs); it's the allocator's per-thread free lists after the burst.
- SSE memory: each Tern subscriber has its own unbounded channel, so 50 subscribers x 50,000
  queued events hold more than axum's single shared broadcast ring (peak RSS 36-39 MB vs
  42-43 MB here, but earlier 20,000-event runs had Tern at 44 MB vs axum's 41 MB). The ring is
  not free either: `tokio::sync::broadcast` drops events for subscribers that fall more than its
  capacity behind (the Rust app only passes because 50,000 < its 65,536-slot ring; at 100,000
  events axum's subscribers lose events and never finish). Tern and Go deliver every event.
- Logging: Tern's `web.logger()` buffers lines and writes them in batches (at 16 KB, and at
  least every 100 ms). The Rust app uses `tracing-appender`'s non-blocking writer (a background
  thread); the Go app uses `log.Printf`, which writes each line directly. Part of Go's middleware
  cost is that.
- gzip (not in the table): `web.gzip()` uses a small built-in deflate encoder (fixed Huffman
  codes, so it needs no zlib and works in static builds); its output is about 20% larger than
  zlib level 6.
- The HTTP client speaks plain `http://` only (no TLS), so reqwest is configured without TLS too.

**Problems the benchmarks found, now fixed:**
a WebSocket read buffer that kept growing (RSS rose 40 MB per few seconds of echo), SSE
subscribers that never noticed a closed client, per-event SSE writes (Tern was 30x slower than
axum at fan-out before `forward`), and the runtime's stack-frame compression costing ~13% of
CPU on a WebSocket server (reported to and fixed in runtime/async.h: frames are now plain-copied
until a worker holds more than 256 parked tasks).
