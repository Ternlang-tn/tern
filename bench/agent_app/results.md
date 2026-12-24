# Agent-built apps: results

The same link shortener ([SPEC.md](SPEC.md)), written by a coding agent from an empty
directory in each language, on 2026-09-29, then measured by [run.tn](run.tn): the black-box
acceptance test ([accept.tn](accept.tn), 32 checks), and `GET /{slug}` (a redirect that also
counts the click) under 128 keep-alive connections for 5 s. macOS, Apple M-series, 14 cores
(the load generator gets 6), on a machine shared with other work, so rates move between runs;
CPU per request is the steadier measure. How the agents got on writing Tern is a separate,
diagnostic note: [usability.md](usability.md).

## 2026-12-23: four languages

Fresh agents (Claude Sonnet), one per language, from [SPEC.md](SPEC.md) and an empty directory; none load-tested. Three
rounds, medians. Sources in [apps/](apps/). All pass 32/32 with exact counts.

| build | redirects/s | CPU per redirect | code (tests) | deployed | idle | under load |
|---|---:|---:|---:|---:|---:|---:|
| Tern, as written (clicks saved in the background) | 157,281 | 30.8 µs | 295 (163) | 536 KB | 3.0 MB | 12.8 MB |
| Tern, each click committed first | 143,719 | 46.5 µs | 295 (163) | 536 KB | 3.0 MB | 20.5 MB |
| Rust (axum, rusqlite) | 160,582 | 31.7 µs | 823 (319) | 2.7 MB | 21.6 MB | 28.7 MB |
| Go (net/http, go-sqlite3) | 139,561 | 42.1 µs | 800 (257) | 7.4 MB | 24.3 MB | 28.7 MB |
| TypeScript (Fastify, better-sqlite3) | 103,073 | 10.0 µs | 424 (251) | 70.5 MB | 77.0 MB | 200.3 MB |

- Rust, Go and TypeScript commit every click before they redirect, many clicks to a transaction. The Tern agent used
  `exec_later` (a crash loses the last ~50 ms); the site shows the second row, the same app with `exec` in that one place.
- All four hash a dummy password at startup (Argon2id in three of them, 19 MB). Tern kept that memory too until this
  benchmark showed it: it idled at 22 MB before 13b64f6, which was made between the first rounds and these.
- Memory is what macOS charges the process (footprint); `ps` adds some 18 MB of shared system libraries to each.
- "Deployed" is what start.sh needs: the binary, or dist and node_modules. The earlier tables count the whole directory.
- The apps from September are lost, so its numbers below can't be compared with these row by row.

## September 2026: where it ended

Three alternating rounds (load average 14-24 throughout; medians, and the three CPU readings).
All three apps cache the link lookup in memory and write clicks in the background (a crash can
lose the last ~50-100 ms of clicks); all pass 32/32 with exact counts.

| build | redirects/s | CPU per redirect | p99 | code (tests) | on disk | idle RAM |
|---|---:|---:|---:|---:|---:|---:|
| **Tern** | 146,260 | 22.5 / 23.3 / 24.8 µs | 3.1 ms | 273 (148) | 408 KB | 4.4 MB |
| Go | 153,862 | 32.0 / 34.3 / 26.7 µs | 2.9 ms | 805 (347) | 13.6 MB | 18.6 MB |
| TypeScript | 46,582 | 22.5 / 20.3 / 21.2 µs | 5.8 ms | 502 (278) | 25.8 MB | 89.6 MB |

With the same design, Tern serves about 95% of Go's redirects per second at about 25% less CPU
per request, in a third of the code, with 1/33 the disk footprint and a quarter of the idle
memory. Node is a third of either (one thread).

## How it got there

### First builds: Tern had the slowest hot path

The first apps wrote each click to SQLite on the request (Tern, TypeScript) or counted in
memory (Go):

| build | code (tests) | on disk | redirects/s | p99 | idle RAM | RAM under load |
|---|---:|---:|---:|---:|---:|---:|
| Tern | 279 (172) | 396 KB | 5,525 – 12,343 | 111 – 274 ms | 4.4 MB | 25 – 73 MB |
| TypeScript | 381 (236) | 25.8 MB | 18,675 | 69 ms | 73.4 MB | 73.6 MB |
| Go | 750 (418) | 14.0 MB | 114,734 | 8.6 ms | 19.2 MB | 36.9 MB |

Why: every Tern server thread has its own SQLite connection, so 128 concurrent `UPDATE`s met at
SQLite's file lock and the losers slept in the busy handler (1-5 ms a try). Node has one thread
and one connection, so its writes never collide.

### Write batches (group commit) in the runtime

`runtime/db_writer.h` (and "Many writers at once" in docs/packages/sqlite.md): a single write from a
task joins its thread's write batch, one transaction that the thread's other ready tasks add
to, committed once for all of them; threads' batches take turns in memory. Each statement
still returns only after its commit. The same app, rebuilt, side by side:

| build | redirects/s | CPU per redirect | p99 | RAM under load |
|---|---:|---:|---:|---:|
| Tern, before | 14,740 | 75.7 µs | 93 ms | 82.5 MB |
| **Tern, write batches** | **67,145** | **25.1 µs** | **7.0 ms** | **42.3 MB** |
| TypeScript | 43,511 | 21.7 µs | 7.3 ms | 110.0 MB |
| Go (clicks in memory) | 107,486 | 24.2 µs | 6.8 ms | 35.3 MB |

(One run, load average about 32. With 8 connections instead of 128, batching costs about the
same CPU per request as no batching.) Measured and dropped: a lock handed from task to task
(worse: 25,500 to 9,300 writes/s with 8 writers, since every write waited for a thread to
wake), one shared writer connection (throughput up, but 194 µs of CPU per request), and
spinning for the gate (2-3x the CPU at low concurrency).

The same change fixed two bugs its test turned up (tests/run/std_sqlite_batch.tn):
`PRAGMA foreign_keys = ON` applied only to the connection that ran it (deletes from other
threads silently didn't cascade), and `changes()` / `last_insert_rowid()` could report another
task's write (wrong in 41 of 100 concurrent tasks).

### Go's design as a library call: `exec_later`

Go's app was fast by not writing to SQLite on the request. Tern now has that as
`d.exec_later(sql, params)` (queued, committed in order every 50 ms and at exit; `d.flush()`
before an exact read). The first Tern app changed to a `SELECT url` plus `exec_later` of the
`UPDATE`; two alternating rounds, best of the two:

| build | redirects/s (best) | CPU per redirect | p99 (best) |
|---|---:|---:|---:|
| **Tern, `exec_later`** | **179,856** | 20.7 – 24.9 µs | 4.4 ms |
| Go (in-memory counts) | 140,266 | 23.1 – 38.7 µs | 3.7 ms |
| Tern, durable write batches | 113,704 | 35.1 – 36.1 µs | 2.5 ms |
| TypeScript | 20,459 (one round) | 29.4 µs | 37 ms |

Saving every click before answering (the default) costs about a third of the throughput of
`exec_later`. The final apps above were written by fresh agents after these changes.
