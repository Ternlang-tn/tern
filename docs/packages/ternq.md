# ternq

The `ternq` package is a durable message queue: a small server you run, and the client for
it. Use it to hand work to other processes or machines (sending email, resizing images,
webhooks) and keep that work through crashes and restarts. Within one program,
[channels](../std/task.md) are simpler.

## Quick start

```sh
tern add ternq https://github.com/Ternlang-tn/ternq.git
tern build deps/ternq/server/main.tn -o ternq
./ternq --port 7070 --data ./qdata
```

(With Tern 0.0.11 and later, `tern add ternq` is enough.) The server is one binary, for
macOS and Linux. A program that publishes:

```tern check
import ternq

fn main():
    c = ternq.connect("127.0.0.1", 7070)
    if not c.ok:
        print("no ternq server on port 7070")
        return
    for i in 1..4:
        c.publish("jobs", f"resize {i}.png")       # returns once it's on disk
    c.close()
```

And a worker, which waits for messages until it's stopped:

```tern check
import ternq

fn resize(job: str) bool:
    print("done:", job)
    return true

fn main():
    c = ternq.connect("127.0.0.1", 7070)
    if not c.ok:
        print("no ternq server on port 7070")
        return
    s = c.subscribe("jobs", "workers", 16)         # group "workers", 16 unacked at most
    m = ternq.empty_msg()
    while s.next(&m):
        if resize(m.body):
            c.ack(m)
        else:
            c.nack(m)                              # deliver it again
```

Start more workers and they share the messages. A queue is made by its first publish or
subscribe; queue and group names are letters, digits, `.`, `_` and `-`.

## Delivery

- **Groups.** Every group gets every message, and the consumers in one group share them. So
  `workers` can do the jobs while `audit` records them all.
- **At least once.** A message is delivered again if it's nacked, if its consumer disconnects,
  or if it isn't acked within 30 seconds (`--visibility-ms`). Set that above your slowest job,
  and write handlers so that doing one message twice is harmless.
- **Dead letters.** After 5 deliveries without an ack (`--max-attempts`), a message moves to
  the queue `NAME.dlq`, which you read like any other. `m.attempt` counts the deliveries.
- **Prefetch**, the last argument of `subscribe`, is how many unacked messages a consumer may
  hold. Use a small number for slow jobs, so one worker doesn't sit on messages others could do.

## Publishing

```text
fn connect(host: str, port: int) Client
fn connect_auth(addrs: [str], token: str) Client      for a server started with --token
fn connect_many(addrs: [str]) Client                  several servers (see below)
fn publish(c, queue: str, body: str) bool             waits until it's on disk
fn publish_delayed(c, queue: str, body: str, delay_ms: int) bool
fn publish_batch(c, queue: str, bodies: [str]) bool   one round trip for all of them
fn publish_async(c, queue: str, body: str) chan[bool] recv() the result later
```

A `Client` is one connection that any number of tasks can share. Check `c.ok` before using
it: it's false if the server couldn't be reached. After that the client reconnects by itself,
and publishes wait and are sent again, so a message can arrive twice after a lost connection.

A body is text, so send JSON for anything with fields:

```tern check
import json
import ternq

struct Email:
    to: str
    template: str

fn main():
    c = ternq.connect("127.0.0.1", 7070)
    if not c.ok:
        return
    c.publish("email", json.encode(Email("ada@example.com", "welcome")))
    c.publish_delayed("email", json.encode(Email("ada@example.com", "day-two")), 86_400_000)
    c.close()
```

## Consuming

```text
fn subscribe(c, queue: str, group: str, prefetch: int) Sub
fn next(s: Sub, m: mut Msg) bool                      waits; false once the client is closed
fn next_timeout(s: Sub, m: mut Msg, ms: int) bool     false if none came in time
fn ack(c, m: Msg)          fn nack(c, m: Msg)
fn fetch(c, s: Sub, max: int) [Msg]                   what's there now, up to max
fn fetch_wait(c, s: Sub, max: int, ms: int) [Msg]     the same, but wait up to ms for some
fn unsubscribe(c, s: Sub)
fn stats(c, queue: str) str                           JSON: rates, and each group's backlog and unacked
fn queues(c) str                                      JSON: the queues' names
```

`next` has messages pushed to it. To pull them instead, subscribe with a prefetch of 0 and
call `fetch` or `fetch_wait`.

## Running the server

| Option | Default | |
|---|---|---|
| `--host H` | 127.0.0.1 | the address to listen on; `0.0.0.0` for every interface |
| `--port N` | 7070 | |
| `--data DIR` | ./ternq-data | where the messages are stored |
| `--token T` | `$TERNQ_TOKEN` | what clients must present |
| `--sync MODE` | batch | `batch`: fsync before confirming a publish; `interval`: fsync every `--interval` ms and confirm after it; `none`: never fsync, so a power cut can lose confirmed messages |
| `--visibility-ms N` | 30000 | deliver an unacked message again after this long |
| `--max-attempts N` | 5 | deliveries before a message goes to `NAME.dlq` |
| `--follow HOST:PORT` | | run as a follower of that server |
| `--replicas N` | 0 | confirm a publish only once N followers have it on disk too |

The rest are at the top of `deps/ternq/server/main.tn`.

**Other machines.** ternq has no TLS, so keep it on a private network. Give it a token there:
`./ternq --host 0.0.0.0 --token "$SECRET"`, and `ternq.connect_auth(["host:7070"], secret)`.

**Failover.** Run a primary with `--replicas 1` and a second server with `--follow
primary:7070`, and give clients both addresses in one string:
`ternq.connect_many(["primary:7070,second:7070"])`. If the primary dies, the follower takes over
after about 6 seconds and the clients move to it. With one follower, publishes wait while it's away.

**More than one server.** Separate strings, `connect_many(["a:7070", "b:7070"])`, spread the
queues over the servers by name. Queues already on a server don't move when the list changes.

Stop it with Ctrl-C or SIGTERM: it writes what it has and closes. How it works inside, the
protocol and the file format are in the package's
[server/README.md](https://github.com/Ternlang-tn/ternq/blob/main/server/README.md).

## Limits

No TLS, message priorities, expiry per message, or exactly-once delivery. With two servers
cut off from each other, a follower can take over while the old primary still runs: with
`--replicas 1` no confirmed message is lost, but it isn't a consensus protocol.

## Performance

On an Apple M4 Pro, against the same design written in Rust (tokio) and Go:

| | ternq | Rust | Go |
|---|---|---|---|
| publish, 8 producers, fsync | **1,262k/s** | 1,144k/s | 1,074k/s |
| publish, consume and ack, 8 + 8, fsync | **1,497k/s** | 1,050k/s | 1,022k/s |
| latency at 20k messages/s, p99 | **187 µs** | 305 µs | 201 µs |
| recovery, 1M messages after `kill -9` | **36 ms** | 44 ms | 64 ms |

Every scenario, including the ones Rust and Go win, is in
[bench/queue/results.md](https://github.com/Ternlang-tn/tern/blob/main/bench/queue/results.md).
