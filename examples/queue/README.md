# ternq: a durable message queue in Tern

`ternq` is a message broker (named queues, consumer groups, at-least-once delivery,
a durable segmented log with group commit) and `std/queue` is its client. The same
design and protocol are written in Rust (tokio) and Go in `bench/queue/` for the
benchmarks in `bench/queue/results.md`.

```
tern build examples/queue/ternq.tn -o ternq
./ternq --port 7070 --data ./qdata --sync batch        # see the top of ternq.tn for options
```

It listens on 127.0.0.1 unless told otherwise. To serve other machines, give it a token:
`./ternq --host 0.0.0.0 --token "$SECRET"` (or set `TERNQ_TOKEN`); clients then use
`queue.connect_auth(["host:7070"], secret)`.

```python
import queue

fn main():
    c = queue.connect("127.0.0.1", 7070)
    c.publish("jobs", "resize 42.png")               # returns once it's on disk
    s = c.subscribe("jobs", "workers", 64)           # group "workers", 64 unacked at most
    m = queue.empty_msg()
    while s.next(&m):
        print(m.body, m.attempt)
        c.ack(m)                                     # or c.nack(m): redeliver now
```

`examples/queue/qcheck.tn` publishes and consumes 100k messages through `std/queue`
and checks that every one arrived (`./qcheck HOST PORT N`). `bench/queue/crash.tn`
checks durability the hard way: it kills brokers with `kill -9` (30 times in a run),
kills a primary mid-run, and freezes one with `SIGSTOP`, while `examples/queue/qcrash.tn`
publishes and consumes, and it fails if any message the broker acked isn't eventually
acked by every consumer group.

## Layout

| file | what |
|---|---|
| `ternq.tn` | the program: flags, then `broker.serve` or `broker.follow` |
| `broker/server.tn` | the protocol, connections, the queue registry, shutdown, replication |
| `broker/actor.tn` | one queue: its state, group commit, delivery, timers, retention |
| `broker/log.tn` | the on-disk format, segments, checkpoints, recovery |
| `broker/wire.tn` | parsing helpers |
| `broker/qio.c` | the only C: append-only files + fdatasync, CRC-32, signals (about 100 lines) |
| `qcheck.tn` | a client check / benchmark using `std/queue` |
| `qcrash.tn` | the client side of `bench/queue/crash.tn` (durability under `kill -9`) |
| `../../std/queue.tn` | the client library |

## Architecture

- **One task per queue** owns everything about that queue: its messages, groups,
  consumers, timers and log. Connections never touch queue state; they send it
  commands over a channel (`Cmd`), and the queue sends frames back through each
  connection's outgoing channel. No locks around queue state, and different queues run
  on different cores.
- **Per connection**, a reader task parses frames and routes them, and a writer task
  sends whatever piled up in the connection's channel with one `write`.
- **Group commit.** The queue handles every command waiting in its inbox, appending new
  records to one buffer, then hands the buffer to its syncer task, which writes it with
  one `write` and one `fdatasync`, both on `task.blocking`'s thread pool so the disk
  never stalls a worker core. Publishes arriving during that sync go into the next
  batch, so batches grow with load (hundreds of messages per fsync at 64 producers).
- **No copies of bodies.** A message in memory is a span of the string it arrived in:
  its own body for `P`, the whole frame for a `B` batch, the whole segment file after
  recovery (like Rust's `Bytes`). The string is freed when the last message in it has
  been acked by every group. Building records and deliveries uses `s += x[a..b]` and
  `s += f"..."`, which the compiler turns into appends with no temporary string.
- **Durability modes** (`--sync`): `batch` fsyncs every group commit and acks publishes
  only after it; `interval` fsyncs at most every `--interval` ms and acks after the
  fsync that covers the message; `none` writes but never fsyncs and acks after the write
  (the queue task writes the batch itself then: a page-cache write is too quick to be
  worth handing to the syncer).
  `--full` uses `F_FULLFSYNC` on macOS (also flushes the drive's cache; ~6 ms each).
  Consumers only ever get messages that are on disk (per the mode).
- **Consumer groups**: each group gets every message; consumers in one group compete.
  Each consumer has a prefetch window (max unacked). Delivery is at least once: a
  message is redelivered when it's nacked, when its consumer disconnects, or when it
  isn't acked within the visibility timeout (`--visibility-ms`). After
  `--max-attempts` deliveries it goes to `<queue>.dlq` instead.
- **Timers**: visibility deadlines are a FIFO (one timeout for all, so deadlines are in
  delivery order), and entries for acked messages are dropped from its front as it goes,
  so it holds about what's in flight; delayed messages are a min-heap. The queue task
  waits on its inbox with a timeout set to the next deadline (or a waiting pull's).
- **Pulls** (`F`, prefetch 0) answer right away, or with a wait (`c.fetch_wait`) hold on
  until a message arrives or the time is up. Waiting pulls sit in a FIFO per group and
  their deadlines in a min-heap, and pull-only consumers are kept apart from the push
  ones, so thousands of pull consumers cost the queue's loop no more than ten.
- **Attempts** are counted per delivery. Failed ones (nack, timeout, consumer gone) are
  logged, so after a crash or restart a message keeps its count and still ends up in the
  dead-letter queue after `--max-attempts`.
- **Delayed messages**: `P` with `delay_ms > 0` (`c.publish_delayed`).
- **Retention**: when every group has acked everything in a segment, the segment is
  deleted. Messages acked by every group are dropped from memory right away. A new
  group starts at the oldest message some group still needs (or the oldest retained
  message when the queue has no groups yet).
- **Open files.** A queue keeps two files open (its current segment and `acks.log`), and
  queues are made by their first publish or subscribe. `--max-queues` caps how many there
  can be (by default a quarter of the open files limit, which ternq first raises to the
  hard limit); past it, a request that would make a new queue gets `E <id> too many
  queues`. A queue whose files can't be opened anyway (the limit is shared with
  connections) answers its publishes with `E <id> queue ... is unavailable: <why>` and
  tries again (at most every 100 ms) on the next command, while the broker and every
  other queue carry on.
- **Graceful shutdown** (SIGINT, SIGTERM, or an `X` command): stop accepting, every
  queue writes and fsyncs what it has and checkpoints its groups, then connections close.

## Protocol

Each frame is one line of space-separated ASCII fields, followed by raw body bytes when
the line gives a length (the style of Redis, memcached, and NATS). A line is about as
short as a binary header for typical numbers, bodies are never escaped, a line is parsed
in one pass without splitting, and you can type it into `nc`. Everything may be
pipelined; replies carry the request's id.

```
client -> broker
  I <epoch> [<token>]\n                               hello (required first with --token)
  P <id> <queue> <delay_ms> <len>\n<body>             publish
  B <id> <queue> <delay_ms> <n> <len>...\n<bodies>    publish n messages, one ack
  S <sid> <queue> <group> <prefetch>\n                subscribe (prefetch 0: pull only)
  F <sid> <max> [<wait_ms>]\n                         pull up to max messages (waiting up to wait_ms)
  A <sid> <seq> <seq>...\n    N <sid> <seq>...\n      ack / nack (batched)
  U <sid>\n                                           unsubscribe
  T <id> <queue>\n   L <id>\n   H <id>\n              stats / list queues / ping
  Q\n   X\n   R\n                                     close / shut down / become a follower
broker -> client
  V <epoch>\n                                         the answer to I
  K <id>\n   E <id> <message>\n                       ok (for P/B: durable) / error
  M <sid> <seq> <attempt> <len>\n<body>               a message
  F <sid> <count>\n                                   end of a pull
  J <id> <len>\n<json>                                stats / list
primary <-> follower
  W <queue> <segment> <upto> <len>\n<records>         records to append (-> O <queue> <upto>)
  Y / C / D ...                                       acks, checkpoints, deleted segments
  Z -\n                                               heartbeat, every 250 ms
```

`X` and `R` are admin commands: they need `--token`, unless the broker listens only on
the loopback address.

## On disk

`<data>/epoch` holds the data's epoch (see Replication); `<data>/fenced`, if present,
says a newer primary took over; `<data>/.sync/` is a follower's copy in progress. `<data>/<queue>/`: segments
`00000000000000000000.log` (named by their first seq) of records `"<seq>
<deliver_at_ms> <len> <crc32>\n" <body>`; `acks.log` with `G <group> <floor>`,
`A <group> <seq>...` and `T <group> <seq> <attempts>` (a failed delivery) lines;
`groups.ckpt` with each group's floor, next seq, and unacked seqs (with their attempts,
`seq:attempts`). Recovery reads the checkpoint, replays `acks.log`, then reads the
segments, checking CRCs and that seqs are consecutive; it cuts the log at the first bad
or torn record. Unacked messages come back as redeliveries: every message below the
highest acked or requeued one was delivered, so any of those without an ack is
redelivered. Acks aren't fsynced on their own (they ride along with the next batch), so
after a crash an ack may be lost and the message redelivered, which at-least-once allows.

## Distribution

- **Many clients on many machines** against one broker: `--host 0.0.0.0 --token T`.
  Without a token the broker warns, and turns the admin commands off.
- **Sharding**: `queue.connect_many(["h1:7070", "h2:7070"])` spreads queues over
  brokers by rendezvous hashing of the queue name; every client with the same list
  agrees, and adding a broker moves only the queues that now belong on it (about 1/n).
  Queues aren't copied over when that happens.
- **Replication**: `ternq --data ./replica --port 7071 --follow primary:7070` mirrors the
  primary's log, file for file: first everything so far, then every batch as the
  primary writes it (plus acks, checkpoints, and deleted segments), confirming each
  batch. One primary, any number of followers. Each time a follower (re)connects, the
  primary sends everything again; the follower builds that copy in `<data>/.sync/` and
  swaps it in per queue only once it's complete, so a primary that dies mid-copy leaves
  the previous complete copy to promote.
  - **Synchronous with `--replicas N`** on the primary: a publish is acked, and a
    message delivered, only once N followers have it on disk. Then a failover loses no
    acked message. Without it, replication is asynchronous: acks come after the
    primary's own fsync, and the last batches before a crash can be missing on the
    follower. With N followers required and fewer connected, publishes wait. (So in a
    two-broker setup the follower runs with `--replicas 0`: once promoted, it's alone.)
  - **Failover.** A follower that hears nothing from the primary (not even its 250 ms
    heartbeats) for `--promote-ms` (3000), then can't get it back for as long again,
    promotes itself. It takes the next epoch and serves on its own port from the
    mirrored data. Clients given both addresses, `connect_many(["h1:7070,h2:7071"])`,
    move to it by themselves.
  - **Fencing.** A primary that was only frozen or cut off, not dead, must not keep
    taking writes. Every broker has an epoch. Clients tell brokers the highest one
    they've seen, and the promoted follower keeps knocking on the old primary. A broker
    that hears of a higher epoch stops acking, shuts down, and refuses to start again
    until it's restarted as a follower of the new primary.
  - This is primary/backup with fencing, not a consensus protocol: with two brokers and
    a network split, the follower may promote while the old primary still runs. With
    `--replicas 1` the old primary can't ack anything the new one lacks (its follower
    is gone), so no acked message is lost, but its clients wait until they reach the
    new primary. There's no automatic failback; the old primary rejoins as a follower.

## Not supported

TLS (a `tls` std module is on the way); per-message TTL; priorities; exactly-once;
elections among more than two brokers (a follower promotes itself on its own); moving
queues when the shard list changes; message sizes over the 4GB string limit. Queue and
group names are `[A-Za-z0-9._-]`, up to 200 bytes. The Rust and Go twins implement the
single-broker protocol only (no auth, replication, or waiting pulls).
