# Tern

Tern is an experimental language that tries to be **as easy to write as Python,
as simple as Go, and as safe and fast as Rust.** It gets there by having no
references at all.

```python
import http
import db
import json

struct Todo:
    id: int
    title: str

fn handle(req: http.Request, d: db.Db) http.Response:
    todos: [Todo] = []
    d.query_into("SELECT id, title FROM todos", [], &todos)
    return http.json(json.encode(todos))

fn main():
    http.serve(8080, handle, db.open("todos.db"))   # a ~70KB binary
```

`tern` compiles Tern to C, and clang `-O3` builds the C. The compiler is written in Tern
(`compiler/`); `./install.sh` builds it and puts `tern` on your PATH. There's no garbage
collector and there are no lifetimes. Data races and aliasing bugs are compile
errors.

```
tern run   examples/01_values.tn                 # compile + run
tern build examples/web/api.tn -o api && ./api               # a JSON API on :8080
tern check examples/03_races.tn                  # just the safety checks (--json: machine-readable)
tern guide strings                               # the language reference, or one topic of it
tern emit  examples/02_parallel.tn               # show the generated C
TERN_STATS=1 tern run ...                        # count allocations, frees, leaks, copies
tern run tests/runner/main.tn -- all             # the test suites
python3 bench/run.py                             # compute benchmarks vs Go and Rust
python3 bench/web/run.py                         # web server benchmark vs Go and Rust
python3 bench/app/run.py                         # JSON + database app benchmark vs Go and Rust
python3 bench/platforms.py                       # wasm, C boundary, and closure benchmarks vs Rust
tern build --target wasm prog.tn                 # also: --target ios, ios-sim, android
tern build --lib lib.tn -o libx.a                # a C library + x.h (--shared: .dylib / .so)
```

**Learning Tern (people and LLMs):** [docs/reference.md](docs/reference.md) is the complete
language reference, with every example tested; [docs/grammar.md](docs/grammar.md) is the
EBNF grammar; [llms.txt](llms.txt) / [llms-full.txt](llms-full.txt) package it for LLMs; and
[AGENTS.md](AGENTS.md) is for agents working on the compiler. Compile errors come with a
`hint:` when the code looks like Python, Rust, Go, or JavaScript (`def`, `let`, `&&`,
`range()`, `append`, `None`, ...).

## The language in one screen

```python
import math                       # modules: the standard library first, then files/dirs next to your program
from models import User           # or import names directly

struct Point:
    x, y: int

fn scale(p: mut Point, k: int):   # `mut`: the function may change the caller's value
    p.x *= k
    p.y *= k

fn size(p: Point) int:            # return type after the parameters, like Go
    return abs(p.x) + abs(p.y)    # parameters are read-only unless `mut`

fn total(xs: [int]) int:
    t = 0
    for x in xs:
        t += x
    return t

fn main():
    a = Point(3, -4)              # `x = value` creates a variable; types are inferred
    b = a                         # always a copy (cheap: storage is shared until written)
    scale(&b, 10)                 # `&` marks every place a value can change
    xs = [0] * 1000               # arrays: literals, [value] * n, xs.push(v), len(xs)
    parallel for i in 0..len(xs): # data-parallel loop across all cores
        xs[i] = i * i             # iteration i may only write xs[i]
    parallel:                     # each line is a task; the block waits for all of them
        left = total(xs[..500])
        right = total(xs[500..])
    name = "tern"                 # strings: UTF-8 values, copy-on-write
    msg = f"hi {name.upper()}, {len(xs)} items"
    ages = {"ada": 36}            # maps: insertion-ordered, copy-on-write
    ages["bob"] = 25
    for who, age in ages:
        print(who, age, "ada" in ages, ages.get("cy", 0))
    tags = []                     # empty collections take their type from first use
    tags.push("new")
```

The whole language:
- `fn`, `struct`, and `enum`; `if`/`elif`/`else`, `while`, `for i in a..b:`, `for x in xs:`,
  `for i, x in xs:`, `for k, v in m:`, `match`, `break`, `continue`, `return`, `pass`.
- Types: `int`, `float`, `bool`, `str`, `[T]`, `{K: V}` (keys `int` or `str`), structs, enums,
  functions (`fn(int, str) bool`), and `ptr` (an opaque C pointer; `null`, `p.is_null()`).
- Parameters are read-only, `mut` (the caller passes `&x`), or `take` (ownership
  moves in, with no copy).
- `parallel:` runs each line as a task (`do:` groups lines into one task);
  `parallel for` spreads a loop across cores.
- `x.f(args)` means `f(x, args)`; it also finds `f` in the module that defines `x`'s
  type, so `d.exec(...)` calls `db.exec`.
- Strings: `+`, `*`, comparisons, `s[i]`, `s[a..b]`, f-strings, `x in s`, and `find contains
  starts_with ends_with replace trim upper lower split join to_int to_float byte repeat`.
- Arrays and strings slice with `xs[a..b]`, `xs[..b]`, `xs[a..]`; `x in xs` searches.
- Maps: `m[k]`, `m[k] = v`, `k in m`, `m.get(k, default)`, `m.remove(k)`, `m.keys()`,
  `m.values()`, `len(m)`. A missing key in `m[k]` is a runtime error.
- Builtins: `print len push pop copy abs min max sqrt float int str chr url_decode json_quote`,
  and `map filter sort_by`, which take a function.

## Functions as values

```python
struct Button:
    label: str
    on_click: fn(int) str             # a field holding a function

fn twice(f: fn(int) int) fn(int) int:
    return fn(x) f(f(x))              # a lambda: one expression; it captures `f`

fn main():
    k = 10
    add = fn(x: int) x + k            # captures a copy of k, made right here
    k = 99                            # ...so this doesn't change add
    print(add(5), twice(add)(1))      # 15 21
    b = Button("go", fn(n) f"clicked {n} times")   # parameter types come from the field
    print(b.on_click(3))
    fn fact(n: int) int:              # nested functions are closures too, and may recurse
        if n <= 1:
            return 1
        return n * fact(n - 1)
    words = ["pear", "fig", "banana"]
    print(words.filter(fn(w) len(w) > 3).sort_by(fn(w) w).map(fn(w) w.upper()))   # ["BANANA", "PEAR"]
```

- A closure **copies** what it uses when it's created, and that copy is read-only inside it.
  So closures are plain values: no dangling, no cycles (a closure can't contain itself),
  freed by reference counting, and safe to share between `parallel` tasks and server threads.
- Parameters keep their modes: `fn(p: mut Point)` is called as `f(&p)`, and `app.on_event(&app)`
  is refused because the function being called would see `app` change under it.
- `sort_by` is stable. Number keys use a radix sort, which beats Rust's `sort_by_key` below.
- A closure the compiler can see (a lambda passed to `map`, a local that's never reassigned)
  is called directly, so LLVM inlines it like a Rust closure.

## Calling C

```python
extern "math.h":                             # the header's prototypes are used
    fn cbrt(x: float) float

extern "geom.h" source "geom.c" link "m":    # compile a C file along with the program
    fn fill(buf: mut [float], v: float, n: int)      # arrays pass as a pointer to their data
    fn each_sum(n: int, f: fn(int) int) int          # C gets a function pointer + user data
    fn counter_new(start: int) ptr                   # opaque handles
    fn my_floor(x: float) float = "floor"            # a Tern name for a C function

extern "SDL.h" link "SDL2":
    struct Rect = "SDL_Rect":                        # a C struct: C's int fields hold Tern ints
        x, y, w, h: int
    fn SDL_RenderFillRect(r: ptr, rect: mut Rect) int   # C takes `const SDL_Rect*`: pass `&rect`
```

| Tern | C |
|---|---|
| `int` `float` `bool` `ptr` | `int64_t` `double` `bool` `void*` (with a header, C converts to narrower types) |
| `str` | `const char*`: no copy when the string has room for the terminating NUL (most do; literals always). A `str` result is copied; declare it `take str` when C hands over a `malloc`'d string, and Tern frees it |
| `[int]` / `[float]` | `const int64_t*` / `const double*`; with `mut`, writable (made unique first) |
| `mut int` etc. | `int64_t*` (an out-parameter) |
| `fn(int) int` | `int64_t (*)(void* ud, int64_t)` plus `void* ud`: C calls the Tern closure back |
| an `extern` struct | the C struct, converted field by field (so 32-bit `int`, `float`, and `unsigned char` fields work). By value, or with `mut` as a pointer (`T*` or `const T*`), with changes copied back |

Everything else (Tern structs, maps, `[str]`) is a compile error. Without a header (`extern:`),
The compiler declares the functions itself, so their C types must be exactly the ones above.

## Tern as a library (C, Swift, Kotlin, Python, JavaScript)

```python
export fn describe(csv: str) str:            # callable from C as `char* describe(const char*)`
    ...
```

`tern build --lib lib.tn -o libstats.a` writes the static library and `stats.h`
(`--shared` makes a `.dylib` / `.so`). The runtime starts on the first call, on whatever
thread makes it, and several host threads may call in at once. A runtime error inside an
exported call returns `0` / `NULL` to the caller and sets `tern_last_error()` instead of
ending the process; the header marks which functions can fail, and functions that can't
fail skip the error handling entirely. Returned strings are freed with `tern_free()`.

- `examples/embed/`: C calling Tern from two threads (plus Python via `ctypes`, in `tests/embed/`).
- `examples/mobile/ios/`: Swift calling Tern on the iOS Simulator from GCD threads.
- `examples/mobile/android/`: Kotlin/Java via JNI; the `.so` runs on an Android emulator.
- `examples/wasm/`: JavaScript calling Tern in Node and the browser (below).

## Targets: Linux, WebAssembly, iOS, Android

`--target t` (default: this machine). Each one runs the test suite
(`tern run tests/runner/main.tn -- run --target=t`; `--mobile` also runs the Swift and JNI demos):

| target | what | where the tests run |
|---|---|---|
| `native` | macOS or Linux, this machine | here |
| `macos-x86_64` | Intel Macs | Rosetta 2 |
| `linux`, `linux-x86_64` | desktop / server Linux (glibc) | Docker (arm64 natively, x86-64 via Rosetta) |
| `linux-static`, `linux-static-x86_64` | one fully static executable (musl): runs on any Linux, even in a `FROM scratch` container | Docker (Alpine) |
| `wasm` | WebAssembly + WASI, one thread | wasmtime, Node |
| `wasm-threads` | WebAssembly with shared memory: `parallel` runs on Web Workers | Node, Chromium |
| `ios`, `ios-sim` | iPhone / iPad (arm64) | iOS Simulator |
| `android`, `android-x86_64` | Android (NDK) | arm64 emulator |

- **WebAssembly** (WASI). `tern build --target wasm app.tn` makes a program for wasmtime,
  Node, or any WASI host. `tern build --lib --target wasm lib.tn -o lib.wasm` makes a
  library plus `lib.mjs`, a loader for browsers and Node, and `lib.d.ts`:

  ```js
  import { load, TernError } from './lib.mjs';
  const lib = await load();
  lib.count_primes(1_000_000);    // 78498n  (int <-> bigint, str <-> string, float <-> number)
  lib.char_at('abc', 10);         // throws TernError: index 10 out of bounds; the module keeps working
  ```

  With `--target wasm`, `parallel` blocks run their tasks one after another (the race checks
  still apply). With **`--target wasm-threads`** they run in parallel: the generated loader
  starts a pool of Web Workers (worker_threads in Node) on the module's shared memory, and
  threads are started through `Atomics`, without the event loop. In a browser, load it from a
  Worker, on a page served with cross-origin isolation (`examples/wasm/threads/serve.py`):
  counting primes goes from 326ms on 1 thread to 22ms on 14 in Chromium. The same host runs
  any WASI-threads module (Rust's too; see the benchmarks). `tern run --target wasm-threads`
  runs programs under Node. SQLite and the web server aren't available on wasm.
  Needs `brew install llvm lld wasi-libc wasi-runtimes` (or a wasi-sdk).
- **Linux** has been tested on Debian (glibc) and Alpine (musl) in Docker, including the epoll
  web server. From a Mac, `--target linux` builds and runs inside a container
  (`tests/linux/Dockerfile`). `--target linux-static` makes the web API example a 133KB
  executable that serves requests from an otherwise empty container image.
- **iOS** (arm64 device or Simulator, via Xcode's clang): executables, and `--lib` static
  libraries for apps. SQLite comes from the SDK.
- **Android** (NDK r2x): executables and `--lib --shared` `.so` files for JNI.
  The web server runs there too. The NDK has no SQLite.
- **Windows** isn't supported yet.

The fast native runtime finds each thread's heap from its (64MB-aligned) stack. Libraries
and the other targets use the **portable runtime** instead (`--portable` on native): the
heap is found through thread-local storage, so Tern code can run on threads it didn't
create, and the heap region is reserved wherever the OS allows (shrinking until it fits,
which iOS needs). It costs nothing measurable except about 20% on allocation-heavy code.

## Enums and `match`

```python
enum Shape:
    Circle(radius: float)
    Rect(w: float, h: float)
    Empty

enum Expr:                            # recursive fields are boxed for you (no Box<T>)
    Num(v: int)
    Add(l: Expr, r: Expr)

fn area(s: Shape) float:
    match s:
        Circle(r):
            return math.pi() * r * r
        Rect(w, h):
            return w * h
        Empty:
            return 0.0

s = Shape.Rect(w=2.0, h=3.0)
```

- Build variants with `Enum.Variant(...)` (positional or named values) or `Enum.Variant`.
- `match` must handle every variant, or have a `_:` arm; the compiler lists what's missing.
  Arms bind a variant's values by position (`Rect(w, _)`); bindings are read-only.
- `match` also works on ints, strings, and bools with literal arms (`404:`, `"GET":`, `_:`).
- Enums are values like everything else (copy-on-write, freed automatically). Enums
  whose variants carry no values compare with `==`.
- `match` is a soft keyword, so a function can still be called `match`.

## Packages

Every `.tn` file is a module, and a directory of `.tn` files is one package (its files
share a namespace, like Go). `import models` looks in the standard library
(`library/std/`) and the first-party packages (`library/`), then for `models.tn` or `models/`
next to your main file, then in `deps/`. Use names as `models.User` /
`models.new_user(...)`, or bring them in with `from models import User, new_user`.
Names starting with `_` are private to their module. See `tests/run/packages/`.

## Standard library

| module | what's in it |
|---|---|
| `task` | `spawn(f) task[T]`, `join done cancel`; `channel(n) chan[T]`: `send recv next try_recv recv_timeout close`, `for x in ch`, `select(chans, &x, ms)`; `shared(v) shared[T]`: `get set update`; `sleep yield_now blocking` |
| `net` | TCP for tasks: `listen listen_on accept port stop connect ok error read read_line read_exact write close peer` |
| `web` | axum-style: `router` with `get post put delete patch route any nest fallback ws sse layer wrap`, `serve start`, extractors, middleware (`logger cors request_id timeout bearer_auth auth gzip`), WebSockets, SSE, and an HTTP client (`get post fetch ws_connect`) |
| `queue` | client for the `ternq` broker: `connect connect_many connect_auth publish publish_batch publish_delayed publish_async subscribe next fetch fetch_wait ack nack stats` |
| `http` | `serve(port, handler[, app])`, `Request`, `Response`, `text html json status not_found redirect`, `query_param`, `header`, `match(path, "/users/{id}", &params)` |
| `json` | `encode(any value)` and `decode(text, &value)`: generated per type, no reflection; decode is all-or-nothing |
| `db` | SQLite: `open`, `exec`, `query` (rows as `{str: str}`), `query_into(sql, params, &structs)`; parameters are always bound (no SQL injection) |
| `fs` | `read write append exists remove list mkdir` |
| `os` | `env args exit` |
| `time` | `now now_ms sleep` |
| `fmt` | `fixed(x, digits)`, `cents`, `zero_pad`, `pad_left`, `pad_right`, `thousands` (f-strings have no format specs) |
| `math` | `sqrt floor ceil round log exp sin cos tan pow pi` |
| `random` | `int(lo, hi)`, `float()` (fast, per-thread; not for cryptography) |

Each module's file in `library/std/` documents it.

## Tasks, channels, and sockets

`import task` gives you tasks: green threads like Go's goroutines (or tokio, without
`async`/`await`). Code in a task looks blocking (`ch.recv()`, `h.join()`, `time.sleep`,
`conn.read_line()`), but only the task waits; its core runs other tasks meanwhile.

```tern
import task

fn fetch(id: int) str:
    task.sleep(10)                    # parks this task only
    return f"page {id}"

fn produce(ch: chan[int], n: int):
    for i in 1..n + 1:
        ch.send(i * i)
    ch.close()

fn main():
    hs: [task[str]] = []
    for id in 0..3:
        hs.push(task.spawn(fn() fetch(id)))   # all three run at once
    for h in hs:
        print(h.join())               # an error in the task is raised here
    ch: chan[int] = task.channel(8)   # holds up to 8 values (0: unbounded)
    task.spawn(fn() produce(ch, 5))
    total = 0
    for x in ch:                      # until the channel is closed and empty
        total += x
    print(total)
    hits = task.shared(0)             # shared[int]: one value, many tasks
    fn bump(n: mut int):
        n += 1
    ws: [task[void]] = []
    for i in 0..100:
        ws.push(task.spawn(fn() hits.update(bump)))   # one update at a time
    for w in ws:
        w.join()
    print(hits.get())
```

```output
page 0
page 1
page 2
55
100
```

- **Types.** `task[T]` (a running task and, later, its result), `chan[T]` (send, recv,
  `for x in ch`, `next(&x)`, `try_recv`, `recv_timeout`, `close`), and `shared[T]` (one value
  behind a lock that parks tasks, not threads; `get()` is an O(1) copy-on-write snapshot).
  Copying one of these shares it: they're the language's only shared values, and each
  one is internally synchronized, so the race checks still hold.
- **Sockets.** `import net`: `net.listen(port)`, `l.accept()`, `net.connect(host, port)`,
  `c.read(max)`, `c.read_line()`, `c.read_exact(n)`, `c.write(s)`. Non-blocking underneath,
  and a waiting task parks on its core's kqueue / epoll.
- **Errors.** A runtime error in a task ends that task, not the program; `h.join()` raises
  it again. `h.cancel()` stops a task at its next wait.
- **How it works** (`runtime/async.h`). One worker per core (started only when there's work
  for it), each with a run queue, a timer heap, and a kqueue / epoll poller. A worker's
  tasks share one 64MB stack, so every task can recurse deeply and nothing is mapped,
  protected, or grown per task. When a task waits and another needs the stack, the waiting
  task's frames are copied aside. With many tasks waiting, the copy shrinks to a few words:
  tasks waiting at the same place have nearly identical frames, so each worker keeps
  templates, and a waiting task stores only the words the template (rebased onto that
  task's own pointers) doesn't predict, typically 1 of ~46. Wake-ups are claimed with one
  compare-and-swap per wait, so timeouts and wake-ups race safely. New tasks go to a
  lock-free ring that idle workers steal half of at a time.
- Not on wasm (no threads or stack switching there).

## The `web` framework (axum-style)

`import web` gives routing with path parameters, extractors, middleware, WebSockets,
server-sent events, and an HTTP client, on the task runtime: every connection is a task,
so a handler may wait (a channel, `time.sleep`, an HTTP call) without holding up other
requests. Handlers are closures, so app state is just what they capture (`shared[T]` for
state that changes).

```tern check
import web
import json
import task

struct User:
    id: int
    name: str

fn show_user(req: web.Request) web.Response:
    id = req.param_int("id", -1)
    if id < 0:
        return web.status(400, "bad id")
    return web.json(json.encode(User(id, "ada")))

fn bump(n: mut int) int:
    n += 1
    return n

fn chat(req: web.Request, ws: web.Socket):
    msg = ""
    while ws.next(&msg):
        ws.send("echo: " + msg)

fn main():
    hits = task.shared(0)
    r = web.router()
    r.get("/", fn(req) web.text("hello"))
    r.get("/users/{id}", show_user)
    r.post("/hits", fn(req) web.text(str(hits.update(bump))))
    r.ws("/chat", chat)
    r.layer(web.logger())                  # middleware for the routes above
    r.layer(web.cors("*"))
    web.serve(r, 8080)
```

- Routes: `get post put delete patch route any nest fallback ws sse`, paths with `{id}` and
  `{*rest}`, automatic 404 / 405 (with `Allow`) / HEAD.
- Extractors on `web.Request`: `param param_int query header cookie form json(&v)`.
- Middleware is `fn(req, next) Response`, applied with `r.layer(mw)` (the routes so far) or
  `r.wrap(mw)` (everything). Built in: `logger cors request_id timeout bearer_auth auth gzip`.
  A runtime error in any handler answers 500 and the server keeps running.
- Client: `web.get(url)`, `web.post(url, body, type)`, `web.fetch(web.ClientRequest(...))`,
  with pooled keep-alive connections, timeouts, and redirects (`http://` only, no TLS yet).
- HTTP parsing, the route trie, WebSocket framing, and response writing are C
  (`runtime/web.h`); routing, middleware composition, and the extractors are Tern.
  `library/web/web.tn` lists every function; `examples/web2/app.tn` is a todo API with a live
  event feed, a WebSocket chat, and the middleware stack.

## A message queue broker: `ternq` and `import queue`

`examples/queue/` is a durable message broker written in Tern: named queues, consumer
groups (each group gets every message; consumers in a group share them), at-least-once
delivery with ack / nack, visibility timeouts, redelivery, dead-letter queues, delayed
messages, batch publish, a segmented append-only log with group commit (one `fdatasync`
for many publishes, on `task.blocking`'s thread pool), crash recovery, retention,
sharding across brokers, token auth, and replication (asynchronous, or synchronous with
`--replicas N`) with automatic failover and fencing of a replaced primary. `library/queue/queue.tn`
is the client. `bench/queue/crash.tn` kills brokers with `kill -9` mid-run and checks
that no acked message is lost.

```text
tern build examples/queue/ternq.tn -o ternq && ./ternq --port 7070 --data ./qdata --sync batch
```

```text
import queue
c = queue.connect("127.0.0.1", 7070)
c.publish("jobs", "hello")               # true once the broker has it on disk
s = c.subscribe("jobs", "workers", 64)   # group "workers", up to 64 unacked
m = queue.empty_msg()
while s.next(&m):
    print(m.body)
    c.ack(m)
```

## Web apps

`http.serve(port, handler)` runs an HTTP/1.1 server with an event loop on every core
(kqueue / epoll), keep-alive, pipelining, idle and slow-client timeouts, and a request
size limit. The whole app compiles to one small binary.

- **State.** If the handler takes `app: App`, every thread shares it read-only, so
  requests run fully in parallel. If it takes `app: mut App` and you call
  `http.serve(8080, handle, &app)`, requests that change it run one at a time, so shared
  state can't race (`examples/web/todo.tn`: 200 concurrent POSTs, 200 unique ids).
- **Crashes.** A runtime error in a handler (a missing map key, an index out of bounds,
  a failed SQL statement, even inside a `parallel` task) is logged and answered with a
  500; the server keeps running.
- **Database.** Each server thread gets its own SQLite connection and prepared-statement
  cache. Within one request, reads share a single read transaction (a consistent
  snapshot, and one lock round-trip instead of one per query). Writes close the snapshot
  first, so they behave exactly as usual.

Examples: `examples/web/hello.tn`, `api.tn` (JSON API with shared data), `todo.tn`
(create/update/delete with shared changing state), `crash.tn` (runtime errors become 500s).

## Performance

Apple M4 Pro, 14 cores, macOS, unless a table says otherwise. Every implementation prints the
same answer, runs are interleaved (Tern, Rust, Go, Tern, ...) so background load hits them
alike, and each directory's `results.md` has the full output, the method, and the load average
during the runs. Linux (epoll) numbers are in `bench/linux_results.md`.

> DRAFT: the compute and async tables below are being re-measured on a quiet machine after
> the current runtime changes land. The numbers here come from runs at load average 20+ and
> will change; the conclusions are not expected to.

The short version:
- **Compute: a tie with Rust.** Where both compile the same loop to the same machine code
  (parallel tasks, fork-join, a bit-vector sieve) they're within noise. Rust is 7-13% faster
  on n-body.
- **Allocation-heavy work: ahead of Rust with the system allocator (2.5x on binary-trees) and
  about even with Rust + mimalloc**, thanks to Tern's per-thread allocator. The same holds on
  wasm, where Rust's default wasm allocator is one global lock.
- **Concurrency: ahead of Go everywhere, and ahead of tokio on spawning, timers, and memory per
  task.** tokio wins ping-pong on one worker, and both Go and tokio win the 8-producer channel
  benchmark on many threads (Tern wins it on one).
- **Servers: the highest throughput and the lowest CPU per request on one thread**, 3-10x less
  RAM than Go, and the smallest binaries (70-200 KB).
- **Where Rust wins:** n-body (7-13%), ping-pong on one tokio worker, multi-threaded mpsc,
  batch publishing in the queue broker, and memory while consuming there.

**Web and app servers** (`bench/web`, `bench/app`): the same app in Tern, Go (`net/http`,
`database/sql` + go-sqlite3) and Rust (axum/tokio, serde, rusqlite), 128 keep-alive
connections. With 8 server threads all three hit the load generator's ceiling on this one
machine, so the rows below restrict the server to 1–2 threads, making it the bottleneck.

| requests/s | Tern | Go | Rust axum |
|---|---:|---:|---:|
| plaintext (1 thread) | **171k** | 123k | 152k |
| JSON (2 threads) | **181k** | 160k | 177k |
| 1 DB row → JSON (2 threads) | **156k** | 114k | 142k |
| 20 DB rows → JSON (2 threads) | **104k** | 17k | 27k (88k with a hand-written transaction) |
| RAM under load | **3.5–5 MB** | 17–20 MB | 8–9 MB |
| p99 latency (8 threads) | **0.89 ms** | 1.9 ms | 0.95 ms |
| binary | **70 KB** | 7.6–11 MB | 0.8 MB |
| clean build | **< 1 s** | 13 s | 12 s+ |

The 20-row win comes mostly from Tern's per-request read snapshot. Rust can do the same
by hand (the parenthesized number); Tern does it by default and is still faster.
Go and Rust use real JSON encoders (`encoding/json`, serde), as does Tern (`json.encode`).

**Tasks and channels** (`bench/async`, best of 7, interleaved; `bench/async/results.md`).
The Rust programs spawn their body as a task where that's faster. Code in `#[tokio::main]`'s
own future runs on the main thread, off the workers, and an earlier version of this table
measured that by mistake (it made tokio look 70x slower on ping-pong).

| | Tern | Rust tokio | Go |
|---|---:|---:|---:|
| spawn 1M tasks, join all | **64 ms, 95 MB** | 221 ms, 139 MB | 560 ms, 189 MB |
| ping-pong 1M messages | 165 ms, 1.9 MB | **137 ms**, 2.3 MB | 269 ms, 4.3 MB |
| ping-pong, 1 worker thread each | **161 ms** | 188 ms | 185 ms |
| 8 producers, 1 consumer, 8M messages | 412 ms | 490 ms | **327 ms** |
| the same, 1 worker thread each | **93 ms** | 1,615 ms | 177 ms |
| 100k tasks sleeping 10 ms | **32 ms, 24.6 MB** | 58 ms, 28.8 MB | 98 ms, 93 MB |
| 100k tasks all waiting (1 s) | **24.7 MB** | 28.9 MB | 278 MB |
| TCP echo, 256 connections, 2 threads (`bench/async/echo`) | **148k/s, 2.5 MB** | 131k/s, 6.1 MB | 115k/s, 10.9 MB |

A waiting Tern task costs about 210 bytes (tokio: about 270, Go: about 2.7KB). Channel
hand-offs between cores are where Tern is weakest: with 8 producers on 8 cores, the channel's
lock and the wake-ups cost Tern more than Go's channels. On one core, Tern's are the fastest
of the three.

**The web framework** (`bench/web2`, 1 server thread so the server is the bottleneck;
best of 3 interleaved; `bench/web2/results.md`):

| | Tern `web` | Rust axum | Go net/http |
|---|---:|---:|---:|
| plaintext (req/s) | **163k** | 149k | 119k |
| JSON | **165k** | 146k | 119k |
| `/users/{id}` | **162k** | 142k | 116k |
| logging + CORS + request-id middleware | **157k** | 104k | 101k |
| POST JSON echo | **157k** | 136k | 104k |
| WebSocket echo (msg/s) | **170k** | 149k | 154k |
| SSE fan-out (events/s) | **15.0M** | 3.75M | 0.55M |
| HTTP client, 64 tasks (req/s) | **160k** | 130k (reqwest) | 108k |
| idle RSS / binary | **2.9 MB / 192 KB** | ~10 MB / 1.3 MB | ~10 MB / 8.1 MB |

Tern's p99 latency and CPU per request were the lowest in every row. With 4 server
threads the load generator is the ceiling: Tern still wins every throughput median, with a
few secondary cells within noise (JSON p99 1.03 vs 0.98 ms for axum; client peak memory
9.4 vs 8.5 MB).

**The queue broker** (`bench/queue`, the same broker design and protocol in Rust tokio and Go;
100-byte messages, median of 5; `bench/queue/results.md`):

| | Tern `ternq` | Rust | Go |
|---|---:|---:|---:|
| publish, 1 / 8 / 64 producers, fsync (msg/s) | **545k / 1.26M** / 1.10M | 449k / 1.14M / 1.10M | 428k / 1.07M / 946k |
| publish, 8 producers, no fsync | **1.54M** | 1.19M | 1.09M |
| batch publish, 100 per frame, 8 producers | **10.4M** | 8.91M | 7.45M |
| publish → consume → ack, 8 + 8 | **1.50M** (28 MB) | 1.05M (40 MB) | 1.02M (158 MB) |
| peak memory publishing, 8 / 64 producers | **106 / 167 MB** | 126 / 189 MB | 236 / 371 MB |
| recovery of 1M messages after kill -9 | **36 ms** (136 MB) | 44 ms (163 MB) | 64 ms (246 MB) |
| binary | **369 KB** | 768 KB | 3.8 MB |

Tern uses the least memory in every scenario. Where it doesn't win on throughput: 64
producers without fsync (1.05M vs Rust's 1.14M) and 4 queues (1.32M vs 1.40M), both
measured while the machine was busy; Tern's results there vary more than tokio's. And 1
producer without fsync, where Go leads by 4%.

**Compute** (`bench/`, median of 7 interleaved runs; `bench/results.md`):

| Benchmark | Tern | Go | Rust |
|---|---:|---:|---:|
| 2M tiny parallel tasks | 56ms | 901ms one goroutine each, 97ms batched | 60ms rayon |
| Fork-join fib(44) | 300ms | 476ms | 277ms rayon |
| N-body, single thread | 1472ms | 3575ms | **1282ms** |
| Sieve to 200M | **1130ms, 25MB** | 1514ms, 196MB | 1297ms, 25MB bit vector; 1451ms, 192MB `Vec<bool>` |
| Binary-trees, parallel | **851ms, 67MB** | 4118ms, 245MB | 930ms, 96MB with mimalloc; 2265ms, 72MB system malloc |

- **Tern beats Go on every benchmark** (1.3x to 16x), usually with far less memory.
- **Against Rust it's a tie on compute** (parallel tasks, fork-join, and the sieve once Rust
  uses a bit vector like Tern's `[bool]`). **Rust is faster on n-body**, where both
  compilers generate nearly the same unrolled loop. Binary-trees shows Tern's allocator:
  2.5x ahead of Rust's default allocator, and about even with Rust + mimalloc (which uses 40%
  more memory).
- When both compile the same algorithm to essentially the same machine code, a tie is the
  ceiling. Tern's wins come from things its design allows that Rust's defaults don't.

**WebAssembly, the C boundary, closures** (`bench/platforms.py`, full table in
`bench/platforms_results.md`; wasm runs under wasmtime, Rust built for `wasm32-wasip1`;
threaded wasm runs both languages' `wasm32-wasip1-threads` builds under Node through Tern's host,
with rayon for Rust):

| | Tern | Rust |
|---|---:|---:|
| wasm binary-trees | **3.65s** | 5.98s |
| wasm sieve | **731ms, 33MB** | 747ms, 199MB |
| wasm fib / tasks / nbody | 1.76s / 354ms / 1.42s | 1.76s / 357ms / **1.37s** |
| `.wasm` size (the five programs) | **32–44 KB** | 49–113 KB |
| threaded wasm (14 threads, Node): binary-trees | **0.51s** | TBD with mimalloc; 150s with the default allocator (wasi-libc's dlmalloc is one global lock) |
| threaded wasm: fib / tasks | 210ms / 120ms | 217ms / 121ms |
| calling C: 200M calls + 5M string arguments | **200ms** | 245ms |
| called from C: 200M calls + 2M string calls | **392ms** | 428ms |
| closures: map/filter/sort_by on 2M structs + 50M closure calls | **187ms, 93MB** | 202ms, 103MB |

Where Tern is ahead here: strings go to C without a copy, exported functions that can't fail
skip error handling, `sort_by` on numbers is a radix sort, and an array growing at the end of
the heap region grows in place. N-body stays about 4% behind Rust on wasm, as it does natively.

## Why it's safe without references

1. **Everything is a value.** Values can't point at each other, so nothing can
   dangle (no lifetimes needed) and nothing can form a cycle (reference counting
   frees everything, no GC needed).
2. **Exclusivity.** An `&x` argument can't overlap any other argument of the same call.
3. **Race freedom.** In a `parallel:` block, a variable written by one task can't be
   touched by any other. In `parallel for`, iteration `i` may only write `x[i]`.

| Bug | Go | Rust | Tern |
|---|---|---|---|
| Two tasks write one variable | runtime race, if `-race` catches it | compile error | compile error |
| Parallel loop writes a shared total | runtime race | compile error | compile error with a suggested fix |
| `transfer(&a, &a)` aliasing | allowed | compile error | compile error |
| Use after handing a value off | n/a | compile error | compile error |
| Changing a list while looping over it | allowed | compile error | compile error |
| What you write to get this | n/a | lifetimes, `&`/`&mut`, `Arc<Mutex<>>` | `mut` and `&` |

## The optimizations (all possible because there are no references)

| Optimization | What it does |
|---|---|
| Borrowed read-only params | Exclusivity means a read-only argument can't change or be freed during a call, so passing it costs no refcount work (Rust's borrow, inferred) |
| Uniqueness hoisting / static uniqueness | Escape analysis proves an array is never shared, so copy-on-write checks leave loops or vanish |
| Fixed-length arrays | An unshared, never-pushed array's length is kept in a register and given to LLVM, which removes bounds checks and unrolls loops |
| Per-thread allocator, shared batches | Lock-free LIFO free lists in 8-byte size classes; surplus memory moves between threads in O(1) batches |
| Heap found from the stack | Code runs on 64MB-aligned stacks with the thread's heap at the bottom: masking the frame pointer finds it |
| 8-byte headers, compressed references | Size class in the refcount word; references inside structs/arrays are 32-bit offsets into one heap region (like the JVM and V8), so a tree node is 16 bytes, the same as Rust |
| Layout-preserving release | Freed structures are rebuilt in the same memory layout |
| Bit-packed `[bool]` | 8 flags per byte (Rust can't, since `&mut bool` must address a byte) |
| Work-stealing scheduler | Task records live on the spawner's stack, so spawning never allocates |
| Request-scoped DB snapshots | One read transaction per web request instead of one per query |
| Lengths passed with arrays | A `mut` array whose length can't change travels with its length (like a Rust slice), so after inlining LLVM sees a literal's length and unrolls |
| Direct closure calls | A closure the compiler can identify is called by name, not through a pointer, so it inlines |
| Grow in place | An array at the end of the heap region grows by extending the region: no copy |
| Zero-copy C strings | A string passed to C gets its NUL written into spare capacity instead of being copied |

## Self-hosting (the Tern compiler, written in Tern)

The compiler is written in Tern (`compiler/`), and it is fully self-hosted: `bin/tern`
builds the next `bin/tern`. A fresh checkout starts from `bootstrap/ternc.c`, the compiler
emitted as one C file (see `bootstrap/README.md`).

| stage | what |
|---|---|
| 0. seed (`bootstrap/ternc.c`) | built with any C compiler by `./install.sh` when there's no usable `bin/tern` |
| 1. `tern` built by stage 0 | compiles `compiler/main.tn` into the real compiler |
| 2. `tern` built by stage 1 | emits exactly the same C as stage 1 (a fixed point) |

`tern run tests/runner/main.tn -- bootstrap` checks all three. The compiler's parts:
`syntax/` (lexer, parser), `resolve/` (modules), `checker/`, `codegen/` (C), `targets/`
(native, wasm, Linux, iOS, Android), `diag/` (errors and hints), `lsp/`, and `format/`.
`tern check` takes about 0.02s on the compiler's own source.

## Honest limits

- **N-body is about 5% behind Rust.**
- **Heap limits.** All heap data shares one region of up to 32GB (at a fixed address in
  the fast native runtime; wherever it fits in the portable one, down to 256MB).
  Arrays hold at most 4 billion elements; a value shared by over 16 million holders
  becomes immortal instead of overflowing its count. Stacks reserve 64MB per thread.
  Freed memory is reused, not returned to the OS (except big arrays).
- **No pointers or slices.** Graph-shaped data uses arrays of indices; you pass an array
  plus bounds instead of a view.
- **Copies can hide.** `ys = xs` then `ys[0] = 1` copies all of `xs`.
- **Conservative checks.** For example, `transfer(&pair[0], &pair[1])` is refused.
- **Missing language features:** generics, multi-line lambdas (use a nested `fn`),
  error values (`fs.read` returns `""` on failure; SQL errors are runtime errors),
  constants, and good error recovery in the compiler.
- **Web gaps:** no TLS (use a proxy), no HTTP/2, no chunked request bodies.
- **Platforms:** macOS (arm64, x86-64), Linux (arm64, x86-64), WebAssembly (with or without
  threads), iOS, and Android run the test suite. No Windows yet. On plain `wasm`, `parallel`
  is sequential. On wasm a runtime error in a *program* ends it (a wasm *library* recovers, like
  native ones). In browsers, threaded wasm needs a cross-origin-isolated page and a Worker.
- **Errors in library calls leak.** When an exported function stops with a runtime error, the
  values it was building aren't freed (the call unwinds past them); successful calls never leak.
- **C boundary:** numbers, `bool`, `str`, `ptr`, `[int]`, `[float]`, extern structs of those,
  and functions of numbers cross it; C unions and arrays inside C structs don't yet. A callback given to C must be called during that call and
  on that thread, unless the program is built with `--portable` (or is a library).

## Layout

```
install.sh            builds the `tern` command (bin/tern) and puts it on your PATH
compiler/             the compiler, in Tern: the `tern` command. Each directory is one module:
  main.tn             the driver: commands, flags, build cache, `tern test`, `tern get`
  syntax/             lexer, parser, AST (ast.tn), AST printer (astdump.tn)
  resolve/            module loader: imports, tern.mod / deps/
  checker/            types, builtin tables (tables.tn: every builtin and std C function), checker
  codegen/            C code generator (cgen*.tn)
  targets/            native, wasm, linux, ios, android...: toolchains, running, the wasm JS loader
  diag/               error reporting; hints.tn: hints for habits from other languages
  lsp/, format/       language server; formatter
runtime/              the C runtime, one header per subsystem (tern_rt.h lists them); js/: wasm hosts
library/std/          the standard library, documented at the top of each file
library/web/, queue/, pg/   first-party packages, imported by name like std (`import web`)
bootstrap/ternc.c     stage 0: the compiler as C, for a checkout with no `tern` binary
docs/                 reference.md (the whole language, tested examples), grammar.md (EBNF),
                      tour/, guides/, std/ (one page per module), builtins.md, errors.md, cli.md
llms.txt              an index for LLMs; llms-full.txt (tools/llms.tn) is everything in one file
tests/                run/ (programs with expected output, zero leaks required), reject/
                      (programs the compiler must reject, with the exact errors), embed/ (C,
                      JavaScript, and Python host programs); runner/: the test suites, in Tern
tools/                llms.tn (regenerates llms-full.txt), site/ (the docs website: `tern run tools/site/main.tn`)
examples/             small programs; web/ (web apps), embed/ (Tern from C), wasm/ (Tern from
                      JavaScript), mobile/ (Swift on iOS, JNI on Android), queue/ (the ternq broker)
bench/                compute benchmarks (tern/, go/, rust/); bench/web and bench/app for servers;
                      platforms.py (wasm, ffi/, closures/ vs Rust)
```

Ideas borrowed from Hylo (mutable value semantics), Swift (exclusivity), Koka/Lean
(Perceus reference counting), rayon/Cilk (work stealing), Python (syntax), and Go
(simplicity, packages, return types).
