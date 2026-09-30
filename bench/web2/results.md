# bench/web2: Tern `roost` vs Rust axum vs Go net/http

The same app in three languages (`tern/server.tn`, `rust/src/bin/server.rs`, `go/server/main.go`),
driven by one Go load generator (`load/`), plus each language's HTTP client against one fixed
server (`tern/client.tn`, `rust/src/bin/client.rs`, `go/client/main.go`). Run with
`tern run bench/web2/run.tn` (it builds everything; `THREADS=1` or `THREADS=4` sets the server threads).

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

2026-09-28 08:24, compiler as built before 08:54 (HEAD 2fa4b11 plus working-tree changes). Server threads: 1; load generator: 8 procs, 128 connections, 3s per run, 3 interleaved rounds. Load average during the runs: min 3, median 7, max 9 (14-core machine, shared).

Each cell: best / median (median p99). Higher is better.

| scenario | Tern web | Rust axum | Go net/http |
|---|---:|---:|---:|
| plaintext | **170,226 / 169,108 req/s (852µs)** | 151,264 / 145,882 req/s (1.24ms) | 126,531 / 114,654 req/s (1.84ms) |
| json | **167,844 / 166,620 req/s (873µs)** | 151,943 / 145,617 req/s (1.05ms) | 129,086 / 112,053 req/s (1.85ms) |
| users/{id} | **167,485 / 165,227 req/s (874µs)** | 148,013 / 139,182 req/s (1.15ms) | 122,436 / 110,678 req/s (1.94ms) |
| middleware | **161,895 / 160,363 req/s (904µs)** | 107,935 / 95,476 req/s (2.02ms) | 101,170 / 101,163 req/s (2.13ms) |
| POST /echo | **163,897 / 161,939 req/s (901µs)** | 141,954 / 131,442 req/s (1.34ms) | 102,950 / 97,456 req/s (2.15ms) |
| ws echo | **170,892 / 166,436 msg/s (983µs)** | 156,833 / 144,245 msg/s (1.18ms) | 155,265 / 153,636 msg/s (1.41ms) |
| sse fan-out | **15,983,071 / 15,680,052 events/s** | 3,724,672 / 3,624,242 events/s | 598,367 / 468,892 events/s |

Server CPU time per request (user + system, median µs; lower is better). This is the efficiency measure when the load generator, not the server, is the limit.

| scenario | Tern web | Rust axum | Go net/http |
|---|---:|---:|---:|
| plaintext | **5.9** | 6.8 | 8.7 |
| json | **6.0** | 6.8 | 8.9 |
| users/{id} | **6.0** | 7.1 | 9.0 |
| middleware | **6.2** | 14.2 | 9.9 |
| POST /echo | **6.2** | 7.6 | 10.2 |
| ws echo | **5.9** | 6.9 | 6.5 |

| server | idle RSS | peak RSS under load | binary |
|---|---:|---:|---:|
| Tern web | 3.0 MB | 38.3 MB | 319 KB |
| Rust axum | 10.3 MB | 38.7 MB | 1.3 MB |
| Go net/http | 10.6 MB | 102.1 MB | 8.1 MB |

HTTP client: 64 concurrent tasks/goroutines, keep-alive pool, GET /plaintext on the Rust server (6 threads); client runtimes on 1 threads.

| client | best / median | CPU per request (median) | max RSS |
|---|---:|---:|---:|
| Tern roost.get | 190,001 / 165,863 req/s | 5.9 µs | 3.9 MB |
| Rust reqwest | 145,459 / 122,927 req/s | 8.1 µs | 8.0 MB |
| Go net/http | 110,081 / 105,756 req/s | 9.4 µs | 17.5 MB |

## 4 server threads (the load generator is the bottleneck; an earlier run, 2026-09-27)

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
| Tern roost.get | 172,931 / 170,766 req/s | 19.2 µs | 9.4 MB |
| Rust reqwest | 165,102 / 157,841 req/s | 22.7 µs | 8.5 MB |
| Go net/http | 164,063 / 155,637 req/s | 23.5 µs | 19.6 MB |

## Latency under load (open loop, 1 server thread)

`tern run bench/web2/latency.tn`: first each server's max throughput on GET /json (closed loop,
as above), then `bin_load -rate R` offers a constant R requests per second, wrk2-style. Each of
the 128 connections sends on its own fixed schedule, whatever the server does, and latency
counts from when a request was due, so queueing behind a slow response shows up instead of
being hidden (no coordinated omission). The generator runs with GOGC=off. The first table
offers each server a fraction of its own max; the second offers all three the same rates.
2026-09-28 08:32, same compiler as above.

GET /json, 1 server thread, 128 connections, 10s per run, median of 3 interleaved rounds. Load average during the runs: min 6, median 8, max 11 (14 cores, shared).

Max throughput (closed loop, median of 3): Tern web 163,347 req/s, Rust axum 142,447 req/s, Go net/http 109,904 req/s

### Offered load as a fraction of each server's own max

| server | offered | achieved req/s | p50 | p99 | p99.9 |
|---|---:|---:|---:|---:|---:|
| Tern web | 50% (81,674) | 81,649 | 23µs | 153µs | 2.36ms |
| Rust axum | 50% (71,224) | 71,212 | 23µs | 342µs | 2.81ms |
| Go net/http | 50% (54,952) | 54,948 | 26µs | 373µs | 2.14ms |
| Tern web | 80% (130,678) | 130,627 | 35µs | 10.38ms | 23.95ms |
| Rust axum | 80% (113,958) | 113,907 | 30µs | 3.69ms | 15.01ms |
| Go net/http | 80% (87,923) | 87,890 | 36µs | 4.89ms | 18.07ms |
| Tern web | 100% (163,347) | 163,198 | 32.12ms | 59.12ms | 61.25ms |
| Rust axum | 100% (142,447) | 142,283 | 668µs | 26.90ms | 29.64ms |
| Go net/http | 100% (109,904) | 106,523 | 190.21ms | 413.56ms | 427.16ms |
| Tern web | 120% (196,016) | 164,381 | 952.29ms | 1.90s | 1.92s |
| Rust axum | 120% (170,936) | 144,182 | 965.46ms | 1.84s | 1.86s |
| Go net/http | 120% (131,885) | 110,638 | 903.58ms | 1.90s | 1.92s |

### Same offered load for all three

| server | offered | achieved req/s | p50 | p99 | p99.9 |
|---|---:|---:|---:|---:|---:|
| Tern web | 54,952 req/s | 54,951 | 21µs | 68µs | 695µs |
| Rust axum | 54,952 req/s | 54,950 | 22µs | 169µs | 3.96ms |
| Go net/http | 54,952 req/s | 54,951 | 27µs | 414µs | 5.77ms |
| Tern web | 98,914 req/s | 98,889 | 24µs | 160µs | 7.89ms |
| Rust axum | 98,914 req/s | 98,887 | 26µs | 1.67ms | 9.68ms |
| Go net/http | 98,914 req/s | 98,882 | 131µs | 11.03ms | 25.10ms |

Reading it:
- **At the same offered load, Tern has the lowest tail**: p99 68µs vs axum's 169µs and Go's
  414µs at 55k req/s, and 160µs vs 1.67ms and 11ms at 99k req/s.
- **Near its own saturation, Tern's tail grows faster than axum's.** At 80% of each server's
  max, Tern (131k req/s offered) has a p99 of 10.4ms against axum's 3.7ms (at 114k). The cause
  isn't diagnosed yet (the load generator sends one request at a time per connection, so it
  isn't pipelining). At 100% and above every server queues without bound, as expected; the
  numbers there mostly measure the backlog.
- On Linux (bench/linux_results.md), at equal load Tern's p99 is lower at 79k req/s and a little
  higher at 143k; near saturation axum's tail stays lower there too.

### Re-run after the scheduler changes (2026-09-28 11:40, RUNTIME)

Tern web vs Rust axum only, GET /json, 1 server thread, 128 connections, `bin_load -rate`
for 4 s after a 2 s warm-up, one server at a time, interleaved; load average 4-6 (14 cores,
shared). Closed-loop max in this run: Tern 167,161 req/s, axum 139,360 req/s.

Same offered load (two rounds, p99 / p99.9):

| offered | Tern web | Rust axum |
|---|---:|---:|
| 70,000 req/s | 345µs / 2.95ms; 68µs / 848µs | 331µs / 2.33ms; 59µs / 401µs |
| 100,000 req/s | 19.7ms / 30.1ms; 483µs / 4.10ms | 764µs / 3.07ms; 162µs / 1.16ms |
| 125,000 req/s | 487µs / 2.20ms; 931µs / 3.55ms | 650µs / 3.59ms; 326µs / 1.52ms |

Same utilization, each at a fraction of its own max (two rounds, p50 / p99 / p99.9):

| utilization | Tern web | Rust axum |
|---|---:|---:|
| 80% (Tern 134k, axum 111k) | 33µs / 417µs / 1.78ms; 30µs / 579µs / 1.70ms | 26µs / 190µs / 1.18ms; 23µs / 283µs / 2.80ms |
| 95% (Tern 159k, axum 132k) | 187µs / 2.33ms / 3.54ms; 215µs / 4.80ms / 5.82ms | 45µs / 2.67ms / 5.34ms; 50µs / 5.07ms / 8.18ms |

Reading it: at 95% utilization the two tails are alike. At 80% utilization, and at some
equal rates, axum's p99 is about half of Tern's, and Tern shows occasional multi-ms runs
(one 100k run had p99 19.7ms; the next 483µs). A profile of the 1-thread server at 100k
req/s shows nothing but syscalls and idle polling (read, writev, kevent), so these look
like the server thread being descheduled on the shared machine rather than work the
runtime does; not yet explained. The 10.4ms p99 at 80% in the table above didn't reproduce
at this load average. The multi-thread changes (handing a handler to an idle worker when the
connection's worker is busy; yielding between pipelined requests) don't apply at 1 thread.
Server instructions per request (closed loop, including idle polling), before / after those
changes: 1 thread 27,073 and 26,989 / 26,944 and 26,875 (unchanged); 4 threads
40,794 and 36,518 / 41,588 and 44,950 (noisy: idle workers' spinning is counted).

## Latency under load, 4 server threads (Tern vs axum)

`THREADS=4 LOADS=0.5,0.8,0.95 SERVERS=Tern,Rust tern run bench/web2/latency.tn`. This measures
RUNTIME's handler offload (a request moves to another worker only when 2+ are ready) and the
fairness yield between pipelined connections. 2026-09-28 12:28, `bin/tern` of 10:58 (HEAD
2fa4b11 plus working-tree changes). With 4 threads both servers are near the load generator's
ceiling (~165k req/s), so the fractions are of nearly the same rate.

GET /json, 4 server thread(s), 128 connections, 10s per run, median of 3 interleaved rounds. Load average during the runs: min 6, median 10, max 13 (14 cores, shared).

Max throughput (closed loop, median of 3): Tern web 165,243 req/s, Rust axum 163,099 req/s

### Offered load as a fraction of each server's own max

| server | offered | achieved req/s | p50 | p99 | p99.9 |
|---|---:|---:|---:|---:|---:|
| Tern web | 50% (82,622) | 82,592 | 27µs | 115µs | 4.19ms |
| Rust axum | 50% (81,550) | 81,532 | 25µs | 76µs | 5.89ms |
| Tern web | 80% (132,194) | 132,114 | 54µs | 5.24ms | 16.09ms |
| Rust axum | 80% (130,479) | 130,366 | 52µs | 5.66ms | 17.04ms |
| Tern web | 95% (156,981) | 156,881 | 148µs | 22.35ms | 28.06ms |
| Rust axum | 95% (154,944) | 154,805 | 86µs | 20.83ms | 25.64ms |

At 4 threads Tern and axum are within noise of each other at every load: the same p50, and
p99 / p99.9 within a few ms either way. Tern no longer shows the tail growth near saturation
that it has on 1 thread (above). The Linux run of the same test is inconclusive (an
oversubscribed VM; see bench/linux_results.md).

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
- Memory: 3.0 MB idle vs ~10 MB, a 319 KB binary vs 1.3 MB / 8.1 MB, and a client that peaks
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
- Logging: Tern's `roost.logger()` buffers lines and writes them in batches (at 16 KB, and at
  least every 100 ms). The Rust app uses `tracing-appender`'s non-blocking writer (a background
  thread); the Go app uses `log.Printf`, which writes each line directly. Part of Go's middleware
  cost is that.
- gzip (not in the table): `roost.gzip()` uses a small built-in deflate encoder (fixed Huffman
  codes, so it needs no zlib and works in static builds); its output is about 20% larger than
  zlib level 6.
- The HTTP client speaks plain `http://` only (no TLS), so reqwest is configured without TLS too.

**Problems the benchmarks found, now fixed:**
a WebSocket read buffer that kept growing (RSS rose 40 MB per few seconds of echo), SSE
subscribers that never noticed a closed client, per-event SSE writes (Tern was 30x slower than
axum at fan-out before `forward`), and the runtime's stack-frame compression costing ~13% of
CPU on a WebSocket server (reported to and fixed in runtime/async.h: frames are now plain-copied
until a worker holds more than 256 parked tasks).
