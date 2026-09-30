# bench/async: tasks and channels, Tern vs Rust tokio vs Go

`tern run bench/async/run.tn` builds each benchmark in all three languages, checks that they
print the same answer, and runs them interleaved (Tern, Rust, Go, Tern, ...) so background
load hits them alike. Each cell shows the best and median wall time and the peak RSS.

How the programs are set up, so the comparison is fair:
- `main()` is a task in Tern and a goroutine in Go. In Rust, the future that
  `#[tokio::main]` runs is driven by `block_on` on the main thread, not on a worker, so in
  the earlier version of pingpong and mpsc every channel hand-off crossed threads. That made
  tokio look 70x slower than it is. pingpong and mpsc now spawn their body as a task. spawn,
  timers and idle measured faster spawning from the main thread, so they stay there: each
  Rust program uses whichever placement is faster for Rust.
- The "1 thread" rows pin each runtime to one worker (`TERN_ASYNC_THREADS=1`,
  `TOKIO_WORKER_THREADS=1`, `GOMAXPROCS=1`). Then channel hand-offs never cross cores, which
  is the best case for message-passing benchmarks. It is also how a sharded, thread-per-core
  server runs.
- Same channel capacities everywhere (1 for pingpong, 1024 for mpsc). tokio's `mpsc` is
  its standard bounded channel; Go uses built-in channels.
- Release builds: Rust with LTO fat, codegen-units 1, panic=abort; Go 1.25 defaults; Tern
  `ternc build`.

`tern run bench/async/ab.tn -- [--linux] [save]` is a quick A/B check of pingpong and mpsc for
runtime changes (macOS, or Linux in Docker).

## Apple M4 Pro (14 cores), macOS, 2026-09-28 09:53: best / median of 7 interleaved runs (load average 6.4 at the start, 5.9 at the end; compiler: `bin/tern` tern 0.1.0 installed 09:38, HEAD 2fa4b11 plus working-tree changes, md5 e976ba2b, with RUNTIME's spawn wake-storm fix)

### spawn: spawn 1M tasks, join them all

| | best | median | peak memory |
|---|---:|---:|---:|
| Tern | **54 ms** | 93 ms | 95.4 MB |
| Rust tokio | 228 ms | 249 ms | 138.9 MB |
| Go | 301 ms | 326 ms | 173.1 MB |
| Tern, 1 thread | 121 ms | 123 ms | 94.1 MB |
| Rust tokio, 1 worker | 253 ms | 272 ms | 138.5 MB |
| Go, GOMAXPROCS=1 | 504 ms | 530 ms | 468.4 MB |

### pingpong: two tasks bounce a counter 1M times over two channels

| | best | median | peak memory |
|---|---:|---:|---:|
| Tern | 74 ms | 75 ms | 1.9 MB |
| Rust tokio | 104 ms | 106 ms | 2.4 MB |
| Go | 202 ms | 206 ms | 4.2 MB |
| Tern, 1 thread | **74 ms** | 75 ms | 1.9 MB |
| Rust tokio, 1 worker | 168 ms | 170 ms | 1.9 MB |
| Go, GOMAXPROCS=1 | 146 ms | 150 ms | 4.0 MB |

### mpsc: 8 producers x 1M messages into one channel (capacity 1024), one consumer

| | best | median | peak memory |
|---|---:|---:|---:|
| Tern | **66 ms** | 67 ms | 2.6 MB |
| Rust tokio | 841 ms | 849 ms | 2.4 MB |
| Go | 366 ms | 377 ms | 4.7 MB |
| Tern, 1 thread | 66 ms | 67 ms | 2.0 MB |
| Rust tokio, 1 worker | 926 ms | 930 ms | 1.9 MB |
| Go, GOMAXPROCS=1 | 135 ms | 137 ms | 3.8 MB |

(mpsc re-run 2026-09-28 16:06 after task migration landed, 5 interleaved runs, load 7-9;
the other tables are from the 09:53 run above. In that re-run they came out the same:
spawn 78, pingpong 75, timers 19, idle 26 MB.)

### timers: 100k tasks each sleep 10ms

| | best | median | peak memory |
|---|---:|---:|---:|
| Tern | **19 ms** | 21 ms | 26.0 MB |
| Rust tokio | 54 ms | 56 ms | 28.9 MB |
| Go | 107 ms | 116 ms | 119.6 MB |
| Tern, 1 thread | 43 ms | 44 ms | 18.0 MB |
| Rust tokio, 1 worker | 64 ms | 67 ms | 28.4 MB |
| Go, GOMAXPROCS=1 | 119 ms | 130 ms | 223.7 MB |

### idle: 100k tasks all waiting at once (each sleeps 1s): memory per waiting task

| | best | median | peak memory |
|---|---:|---:|---:|
| Tern | **1010 ms** | 1020 ms | 26.5 MB |
| Rust tokio | 1036 ms | 1039 ms | 28.8 MB |
| Go | 1211 ms | 1240 ms | 275.6 MB |
| Tern, 1 thread | 1037 ms | 1043 ms | 21.8 MB |
| Rust tokio, 1 worker | 1038 ms | 1049 ms | 28.4 MB |
| Go, GOMAXPROCS=1 | 1115 ms | 1132 ms | 279.8 MB |

(load average at the end: 5.9; 14 cores)

## TCP echo placement (2026-09-29)

`bench/async/echo` (THREADS=8 CONNS=1024, 64-byte messages): a server written as `net.accept` +
`task.spawn` now gets roost.serve's placement (the accepting task's next spawn goes to the worker
serving the fewest connections). Before, a burst of connections stayed on whichever worker was
idle when they arrived. Old and new binaries alternated, load average 38-54 (noisy):

| | round trips/s | p99 |
|---|---:|---:|
| Tern before | 166k, 167k | 32.3 ms, 19.4 ms |
| Tern after | 164k, 163k | 9.0 ms, 14.5 ms |
| Go (same runs) | 162k-169k | 10.8-15.5 ms |
| Rust tokio (same runs) | 161k-166k | 15.9-20.3 ms |

p99 is now level with Go's and below tokio's; throughput is ~2% lower (fewer ready connections per
poll on each worker: less batching), inside this machine's noise. Re-run on a quiet machine.

## Reading the results

- **Tern wins every row here**: spawn (93 ms; tokio 249, Go 326), pingpong (75 ms; tokio 106,
  Go 206), mpsc on macOS (67 ms since tasks can move; Go 377, tokio 849), timers (21 ms; tokio 56, Go 116), and
  memory per waiting task (idle: 26 MB for 100k tasks, tokio 29 MB, Go 276 MB).
- spawn had regressed to 370 ms (median) in an 08:23 run: spawning onto 14 workers set off a
  storm of wake-ups. RUNTIME fixed it before this run.
- **mpsc on Linux was a loss to Go until tasks could move** (fixed 2026-09-28). Go moves a
  goroutine woken by a channel send onto the waking thread's run queue (`runnext`), so the
  producers and the consumer end up sharing one core. A started Tern task used to stay on the
  worker that first ran it (its frames live at that worker's stack addresses), so every
  hand-off crossed cores: 227 ms against Go's 198 on Linux. Counting showed the cost wasn't
  the ~10k sleep/wake cycles (spinning instead of sleeping didn't help) but cores contending
  for the channel: the same run with every task kept on one worker took 60 ms. Now a task
  waiting on a channel or a join moves to the worker that wakes it, if its last run was short
  (it talks more than it computes); its frames go to the same offset on the new worker's
  stack and every address into the old stack slot is rebased (runtime/async.h,
  tern_migrate). A task that computes is handed to an idle worker instead (tern_offload).
  A/B against the old runtime, interleaved, median: macOS 180 -> 60 ms; Linux (Docker, 4
  CPUs) 239 -> 59 ms, with Go at 184 and tokio at 483. pingpong, spawn, timers and idle are
  unchanged or better, and memory per waiting task is the same. Before this, a lock-free
  channel ring (2-4x slower under this contention) and delaying work stealing for freshly
  spawned tasks (4%) didn't close the gap.
- Numbers from before 2026-09-28 in this file ran the Rust pingpong and mpsc on the
  `block_on` thread and showed tokio 10-70x slower; those were wrong and are gone.
