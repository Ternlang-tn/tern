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

`ternc.py` compiles Tern to C, and clang `-O3` builds the C. There's no garbage
collector and there are no lifetimes. Data races and aliasing bugs are compile
errors.

```
python3 ternc.py run   examples/01_values.tn     # compile + run
python3 ternc.py build examples/web/api.tn -o api && ./api   # a JSON API on :8080
python3 ternc.py check examples/03_races.tn      # just the safety checks
python3 ternc.py emit  examples/02_parallel.tn   # show the generated C
TERN_STATS=1 python3 ternc.py run ...            # count allocations, frees, leaks, copies
python3 tests/run.py                             # the test suite
python3 bench/run.py                             # compute benchmarks vs Go and Rust
python3 bench/web/run.py                         # web server benchmark vs Go and Rust
python3 bench/app/run.py                         # JSON + database app benchmark vs Go and Rust
```

## The language in one screen

```python
import math                       # modules: std/ first, then files/dirs next to your program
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
- Types: `int`, `float`, `bool`, `str`, `[T]`, `{K: V}` (keys `int` or `str`), structs, and enums.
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
- Builtins: `print len push pop copy abs min max sqrt float int str chr url_decode json_quote`.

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
share a namespace, like Go). `import models` finds `std/models.tn`, `std/models/`,
`models.tn`, or `models/` next to your main file. Use names as `models.User` /
`models.new_user(...)`, or bring them in with `from models import User, new_user`.
Names starting with `_` are private to their module. See `tests/run/packages/`.

## Standard library

| module | what's in it |
|---|---|
| `http` | `serve(port, handler[, app])`, `Request`, `Response`, `text html json status not_found redirect`, `query_param`, `header`, `match(path, "/users/{id}", &params)` |
| `json` | `encode(any value)` and `decode(text, &value)`: generated per type, no reflection; decode is all-or-nothing |
| `db` | SQLite: `open`, `exec`, `query` (rows as `{str: str}`), `query_into(sql, params, &structs)`; parameters are always bound (no SQL injection) |
| `fs` | `read write append exists remove list mkdir` |
| `os` | `env args exit` |
| `time` | `now now_ms sleep` |
| `math` | `sqrt floor ceil round log exp sin cos tan pow pi` |
| `random` | `int(lo, hi)`, `float()` (fast, per-thread; not for cryptography) |

Each module's file in `std/` documents it.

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

Apple M4 Pro, 14 cores. Full output is in each directory's `results.md`.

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

**Compute** (`bench/`, median of 5; every implementation prints the same answer):

| Benchmark | Tern | Go | Rust |
|---|---:|---:|---:|
| 2M tiny parallel tasks | 26ms | 433ms one goroutine each, 36ms batched | 26ms rayon |
| Fork-join fib(44) | 116ms | 171ms | 114ms rayon |
| N-body, single thread | 1044ms | 2719ms | **~1000ms** (5% faster) |
| Sieve to 200M | **645ms, 25MB** | 729ms, 196MB | 651ms, 192MB |
| Binary-trees, parallel | **277ms, 66MB** | 1575ms, 164MB | 810ms, 66–88MB; 371ms with mimalloc |
| Binary-trees, 1 thread | **1.80s, 68.7MB** | — | 4.60s, 69.2MB; 2.22s with mimalloc |

- **Tern beats Go on every benchmark** (1.1× to 18×), usually with far less memory.
- **Against Rust:** Tern wins the web, database, and allocation-heavy benchmarks, ties
  on parallel tasks, fork-join, and the sieve (with 8× less memory), and is about 5%
  behind on n-body, where both compilers generate nearly the same unrolled loop.
- When both compile the same algorithm to essentially the same machine code, a tie is
  the ceiling. Tern's wins come from things its design allows that Rust's defaults don't.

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

## Self-hosting (the Tern compiler, written in Tern)

The compiler is being rewritten in Tern itself, one stage at a time, with each stage
checked against the Python bootstrap compiler (`python3 tests/selfhost.py`).

| stage | status |
|---|---|
| 1. lexer (`selfhost/lexer.tn`) | done: identical tokens for all 59 `.tn` files in the repo, 5× faster than the Python lexer |
| 2. parser (`selfhost/parser.tn`, AST made of enums) | done: identical ASTs for all 59 files, 12× faster than the Python parser (0.9ms vs 11ms for its own 774 lines) |
| 3. modules, checker | planned |
| 4. C code generator | planned; then Tern compiles itself |

## Honest limits

- **N-body is about 5% behind Rust.**
- **Heap limits.** All heap data shares one 32GB region reserved at a fixed address.
  Arrays hold at most 4 billion elements; a value shared by over 16 million holders
  becomes immortal instead of overflowing its count. Stacks reserve 64MB per thread.
  Freed memory is reused, not returned to the OS (except big arrays).
- **No pointers or slices.** Graph-shaped data uses arrays of indices; you pass an array
  plus bounds instead of a view.
- **Copies can hide.** `ys = xs` then `ys[0] = 1` copies all of `xs`.
- **Conservative checks.** For example, `transfer(&pair[0], &pair[1])` is refused.
- **Missing language features:** generics, closures (in progress),
  error values (`fs.read` returns `""` on failure; SQL errors are runtime errors),
  constants, and good error recovery in the compiler.
- **Web gaps:** no TLS (use a proxy), no HTTP/2, no chunked request bodies.
- **Platforms:** macOS is tested. The Linux (epoll) path compiles but hasn't been run.

## Layout

```
ternc.py              entry point
compiler/             the compiler (Python bootstrap), one file per stage; see compiler/__init__.py
runtime/              the C runtime, one header per subsystem; tern_rt.h lists them
std/                  the standard library modules (http is Tern code; the rest wrap the runtime)
tests/                run.py: programs with expected output (zero leaks required) and
                      programs the compiler must reject, with the exact errors;
                      selfhost.py: self-hosted compiler stages vs the Python compiler
selfhost/             the compiler written in Tern (so far: the lexer and the parser)
examples/             small programs; examples/web/ has web apps
bench/                compute benchmarks (tern/, go/, rust/); bench/web and bench/app for servers
```

Ideas borrowed from Hylo (mutable value semantics), Swift (exclusivity), Koka/Lean
(Perceus reference counting), rayon/Cilk (work stealing), Python (syntax), and Go
(simplicity, packages, return types).
