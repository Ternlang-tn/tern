# ternq vs Rust (tokio) vs Go: message queue broker benchmarks

Three brokers with the same design, wire protocol, log format, group commit, and
fsync policy (`server/README.md` in the ternq package): **ternq** (Tern, the ternq package),
**rustq** (Rust + tokio, release + fat LTO, `rust/`), **goq** (Go 1.25, `go/`). The load
generator (`load/`, Go) runs on the same machine (Apple M4 Pro, 14 cores, macOS). The
machine is shared with other sessions' builds and a Docker VM, so each scenario runs
the three brokers interleaved (Tern, Rust, Go, Tern, ...) five times; the tables give
the best and the median, and the load average is printed as it went.

    bin/tern run bench/queue/run.tn                     # everything (builds all three first)
    bin/tern run bench/queue/run.tn -- e2e lat          # some scenarios; RUNS=3 for fewer runs

Every broker gets a fresh data directory. 100-byte messages. "fsync per batch" is
`--sync batch`: each group commit is one `write` + one `fdatasync`, and a publish is
acked only after the fdatasync covering it. (macOS `fdatasync` doesn't flush the drive's
own cache; `--full` uses `F_FULLFSYNC` in all three, ~6 ms per call, not benchmarked
here.) Peak RSS is the broker's maximum resident set (`/usr/bin/time -l`).

## Summary (medians)

Run on 2026-09-28 with the self-hosted compiler (`bin/tern`), after the memory fixes below.
The load average was 8-9 for the first half of the run and 14-20 for the second (other
work on the machine), so the later rows are noisier.

| scenario | Tern | Rust tokio | Go |
|---|---:|---:|---:|
| publish, 1 producer, fsync | **545k/s** | 449k/s | 428k/s |
| publish, 8 producers, fsync | **1262k/s** | 1144k/s | 1074k/s |
| publish, 64 producers, fsync | 1102k/s | 1103k/s | 946k/s |
| publish, 1 producer, no fsync | 280k/s | 270k/s | **292k/s** |
| publish, 8 producers, no fsync | **1541k/s** | 1192k/s | 1090k/s |
| publish, 64 producers, no fsync | 1045k/s | **1142k/s** | 972k/s |
| publish, 8 producers over 4 queues, fsync | 1320k/s | **1397k/s** | 1149k/s |
| batch publish (100/frame), 8 producers, fsync | **10393k/s** | 8906k/s | 7446k/s |
| publish -> consume -> ack, 8 + 8, fsync | **1497k/s** | 1050k/s | 1022k/s |
| latency at 20k msg/s, p50 / p99 | 64 / **187** us | 73 / 305 us | **62** / 201 us |
| recovery, 1M messages after kill -9 | **36 ms** | 44 ms | 64 ms |
| peak RSS, publish 8 producers | **106 MB** | 126 MB | 236 MB |
| peak RSS, publish 64 producers | **167 MB** | 189 MB | 371 MB |
| peak RSS, 4 queues | **205 MB** | 261 MB | 452 MB |
| peak RSS, batch publish | **448 MB** | 557 MB | 888 MB |
| peak RSS, publish -> consume -> ack | **28 MB** | 40 MB | 158 MB |
| peak RSS after recovering 1M messages | **136 MB** | 163 MB | 246 MB |
| binary size | **369 KB** | 768 KB | 3849 KB |

Tern uses the least memory in every scenario. It is fastest in 5 of the 9 throughput
scenarios and in recovery, and ties on 64 producers with fsync. Where it doesn't win:

- **64 producers without fsync (-8%) and 4 queues (-6%)**: both ran while the load
  average was 14-20. In the 10-run interleaved comparison done on a quieter machine
  (load 11-14) right after the no-fsync change, Tern led 64 producers without fsync
  (1199k vs 1108k), but Tern's spread was wide (896k to 1343k, Rust's 1082k to 1145k). So
  Tern's throughput here is less steady than tokio's under background load. Profiling
  showed every worker about 30% busy and evenly loaded, so this is latency across task
  hand-offs, not a busy core. (These runs predate task migration: a waiting task can now
  move to the worker that wakes it, which took the 8-producer channel benchmark from 227 to
  59 ms on Linux. This table hasn't been re-run since.)
- **1 producer without fsync**: Go leads by 4%, Tern is 4% ahead of Rust.
- **p50 latency**: Go by 2 us; Tern has the best p99.

## What changed since the first run

The first run (Tern 6 of 9, losing batch publish by 16%, consume RSS 95 vs 40 MB,
recovery RSS 254 vs 163 MB) led to these changes:

- **No body copies.** A message in memory is a span of the string it arrived in (the
  body, the batch frame, or the recovered segment), like Rust's `Bytes`. The compiler
  now turns `s += x[a..b]` and `s += f"..."` into appends with no temporary string
  (`design/zero-copy-slices.md`). Batch publish went from -16% to +13% vs Rust.
- **The visibility-timeout FIFO kept an entry per delivery for the whole timeout (30
  s)**, acked or not. It now drops acked entries as it goes, which cut consume RSS from 95 MB
  to 24 MB. (The allocator's cross-thread free lists weren't the cause: small blocks were 7 MB.)
- **Runtime:** `fs.read` leaves room for a NUL, so handing a segment to C (the CRC
  check) no longer copies it per record. Big blocks got 4 size classes per power of two
  (at most 20% slack, down from 50%), and `"".join` allocates once. Recovery RSS went
  from 254 MB to 162 MB, and recovery time from 48 ms to 38 ms.
- **Memory while publishing** (the second pass): delivery times are kept only for
  delayed messages (8 bytes less per message), and freed big blocks of 1 MB and up are
  remapped with fresh pages (on macOS, `MADV_FREE` leaves them resident, so an array
  that grew by doubling kept every size it outgrew). Publishing with 8 producers went
  from 130 to 106 MB (Rust 126), and 64 producers from 213 to 167 MB (Rust 189).
- **No fsync**: the queue writes a batch itself instead of sending it through the
  syncer and `task.blocking`'s thread pool (two thread hand-offs per batch).
- The binary grew from 280 KB to 369 KB: the broker gained auth, synchronous
  replication, fencing, and waiting pulls, and the runtime gained features in the same
  period (file names in runtime errors, among others).

## Durability under kill -9 (`crash.tn`)

`bin/tern run bench/queue/crash.tn` checks that every message the broker acked is eventually
acked by every consumer group:

- the broker `kill -9`ed and restarted 30 times during a run, with a consumer that
  leaves every 7th message unacked at first;
- a primary with `--replicas 1` killed mid-run, with the follower taking over;
- a primary frozen with `SIGSTOP`, so the follower promotes and the old primary, once
  thawed, fences itself.

All pass with 0 acked messages lost. Run against the broker as it was before this pass,
the first check loses 2857 of 20000 acked messages: recovery skipped unacked messages
below a later ack. That bug is fixed.

## Full results

load average at start: 8.6 8.5 9.6; 14 cores; one machine (broker and load generator share it)

binary size: Tern 369 KB, Rust tokio 768 KB, Go 3849 KB

## clients: each implementation's client against each broker (sanity check)

100k messages from 4 publishing tasks, consumed by 4 consumers in one group, every one acked; the client checks each message arrived. Time to publish all / to consume and ack all.

| client \ broker | Tern | Rust tokio | Go |
|---|---:|---:|---:|
| Tern (ternq) | ok: 61 / 265 ms | ok: 99 / 306 ms | ok: 65 / 1119 ms |
| Rust (tokio) | ok: 48 / 302 ms | ok: 36 / 301 ms | ok: 33 / 302 ms |
| Go | ok: 40 / 267 ms | ok: 37 / 268 ms | ok: 28 / 267 ms |

## pub1: publish, 1 producer, fsync per batch

| | best | median | peak RSS (median) |
|---|---:|---:|---:|
| Tern | 668k/s | 545k/s | 30.6 MB |
| Rust tokio | 549k/s | 449k/s | 34.5 MB |
| Go | 664k/s | 428k/s | 76.7 MB |

(load average now 8.3)

## pub8: publish, 8 producers, fsync per batch

| | best | median | peak RSS (median) |
|---|---:|---:|---:|
| Tern | 1600k/s | 1262k/s | 105.6 MB |
| Rust tokio | 1197k/s | 1144k/s | 125.6 MB |
| Go | 1091k/s | 1074k/s | 235.9 MB |

(load average now 8.8)

## pub64: publish, 64 producers, fsync per batch

| | best | median | peak RSS (median) |
|---|---:|---:|---:|
| Tern | 1153k/s | 1102k/s | 166.9 MB |
| Rust tokio | 1165k/s | 1103k/s | 189.1 MB |
| Go | 971k/s | 946k/s | 370.7 MB |

(load average now 14.0)

## pub1-nosync: publish, 1 producer, no fsync

| | best | median | peak RSS (median) |
|---|---:|---:|---:|
| Tern | 305k/s | 280k/s | 30.9 MB |
| Rust tokio | 291k/s | 270k/s | 34.3 MB |
| Go | 303k/s | 292k/s | 77.2 MB |

(load average now 13.4)

## pub8-nosync: publish, 8 producers, no fsync

| | best | median | peak RSS (median) |
|---|---:|---:|---:|
| Tern | 1593k/s | 1541k/s | 108.9 MB |
| Rust tokio | 1230k/s | 1192k/s | 125.5 MB |
| Go | 1124k/s | 1090k/s | 219.2 MB |

(load average now 15.6)

## pub64-nosync: publish, 64 producers, no fsync

| | best | median | peak RSS (median) |
|---|---:|---:|---:|
| Tern | 1097k/s | 1045k/s | 173.0 MB |
| Rust tokio | 1182k/s | 1142k/s | 189.9 MB |
| Go | 993k/s | 972k/s | 367.2 MB |

(load average now 20.1)

## pub8-4q: publish, 8 producers over 4 queues, fsync per batch

| | best | median | peak RSS (median) |
|---|---:|---:|---:|
| Tern | 1529k/s | 1320k/s | 205.4 MB |
| Rust tokio | 1411k/s | 1397k/s | 260.5 MB |
| Go | 1261k/s | 1149k/s | 452.3 MB |

(load average now 20.7)

## batch8: batch publish (100 per frame), 8 producers, fsync per batch

| | best | median | peak RSS (median) |
|---|---:|---:|---:|
| Tern | 11178k/s | 10393k/s | 447.5 MB |
| Rust tokio | 9673k/s | 8906k/s | 557.3 MB |
| Go | 8332k/s | 7446k/s | 888.2 MB |

(load average now 20.1)

## e2e: publish -> consume -> ack, 8 producers + 8 consumers, fsync per batch

| | best | median | peak RSS (median) |
|---|---:|---:|---:|
| Tern | 1777k/s | 1497k/s | 27.6 MB |
| Rust tokio | 1098k/s | 1050k/s | 40.0 MB |
| Go | 1043k/s | 1022k/s | 158.3 MB |

(load average now 19.6)

## lat: latency at 20k msg/s, publish -> delivery, fsync per batch

| | p50 best | p50 median | p99 best | p99 median | peak RSS (median) |
|---|---:|---:|---:|---:|---:|
| Tern | 61 us | 64 us | 142 us | 187 us | 6.3 MB |
| Rust tokio | 73 us | 73 us | 151 us | 305 us | 8.3 MB |
| Go | 59 us | 62 us | 111 us | 201 us | 46.2 MB |

(load average now 13.7)

## recovery: restart after a crash (kill -9) with 1M unconsumed 100-byte messages

| | best | median | peak RSS after recovery (median) |
|---|---:|---:|---:|
| Tern | 35 ms | 36 ms | 136.3 MB |
| Rust tokio | 42 ms | 44 ms | 162.5 MB |
| Go | 60 ms | 64 ms | 246.0 MB |

(load average now 14.3)

