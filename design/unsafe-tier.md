# An unsafe tier for Tern's standard library

Status: proposal. Nothing here is implemented yet.

**Goal:** the runtime underneath tasks, channels, sockets, and the web server
(`runtime/async.h`, `runtime/net.h`, and eventually the rest of `runtime/`) could be
written in Tern, the way tokio is Rust and Go's runtime is Go. User code keeps the
language's guarantees: no references, no data races, no use-after-free.

This list is exactly what the C core uses today, grouped by kind. The design aim is the
smallest set of primitives that lets `async.h`/`net.h` be ported line for line.

## Who may use it

- `unsafe` functions and types can only be named in files under `std/` (or with an
  explicit `ternc --allow-unsafe` flag, for experiments).
- The checker refuses an `unsafe` type in the signature of any public (non-`_`) function,
  so raw memory never reaches user code. User code sees `chan[T]` and `net.Conn`, as
  today.
- `tests/reject` gets a test for every rule.

## Primitives the core needs

| Kind | What `async.h` / `net.h` do with it | Proposed Tern form |
|---|---|---|
| Raw memory | worker structs, run queues, timer heap, wait records, channel ring buffers, socket state table, read buffers | `raw.alloc(n) Raw`, `raw.free(p)`, `p.load_i64(off)`, `p.store_i64(off, v)` (plus i32/u8/ptr), `raw.copy(dst, src, n)`, `raw.find_byte(p, n, b)`; `Raw` is an unmanaged address (like `ptr`, but with arithmetic `p + n`) |
| Atomics | task state machine (CAS), wait tokens (claim = CAS), spinlocks, idle counters, refcounts | `p.atomic_load(off, order)`, `atomic_store`, `atomic_swap`, `atomic_cas(off, old, new) bool`, `atomic_add`; `order` ∈ relaxed/acquire/release/seq_cst; `unsafe.relax()` (pause/yield hint) |
| Values in raw memory | channel slots and task results hold any `T`; shared cells | `raw.put[T](p, off, take v)` moves a value in (no retain); `raw.take[T](p, off) T` moves it out; `raw.drop[T](p, off)`. The compiler supplies T's size/retain/release (today's generated `tern_ty`), so the runtime stays generic |
| Handle types | `chan[T]`, `task[T]`, `shared[T]` are refcounted blocks with a destructor | `unsafe handle Chan[T]: ...` declares a refcounted block type with a `drop` function; the language's `chan[T]` becomes an alias for it |
| Function values | a task holds its closure; generated thunks call it and store the result | `raw.put`/`take` on `fn` values (they're values already); calling a `fn` stored in raw memory after `take` |
| Stack switching | `tern_ctx_swap` / `tern_ctx_new` (18 instructions of asm per CPU) | intrinsics `unsafe.stack_init(top, f) Raw` and `unsafe.switch(save_at Raw, to Raw)`; the asm stays in the compiler |
| Unwinding | a runtime error in a task lands in its worker's scheduler (`fail_jb`) | `unsafe.catch(f) bool` (run f; false if it raised) with the message in `unsafe.last_error()`. It maps to `_setjmp`, and is only valid while f's frames exist |
| Globals / thread-locals | the worker array, `tern_w` (this thread's worker), `tern_scope_depth`, per-thread error text | `unsafe global name: T` and `unsafe thread_local name: T` at module level (only in `std/`) |
| Syscalls | `socket bind listen accept connect read write close fcntl setsockopt getsockname getpeername getaddrinfo`, `kqueue kevent64` / `epoll_* eventfd`, `mmap mprotect madvise`, `clock_gettime`, `sigaction sigaltstack`, `pthread_create`, `nanosleep`, `poll`, `errno` | mostly plain `extern` declarations. They need **C structs across the boundary** (the extern-struct work in progress covers `kevent64_s`, `epoll_event`, `sockaddr_*`, `addrinfo`, `stack_t`), plus `Raw` parameters for buffers and `unsafe.errno()` |
| Memory ordering around calls | the TLS-caching hazard doesn't arise because tasks never migrate | nothing new; documented as an invariant |

## What stays out of Tern, even then

- The 18 instructions of context-switch asm and the `_setjmp` catch point: they become
  compiler intrinsics, as in Go (`.s` files) and Rust (`core::arch::asm!`).
- The allocator's fast path (`tern_me()`, which masks the frame address). It could be
  written with `Raw` and atomics, but it's inlined into every allocation and is better
  as an intrinsic.

## Porting order

1. `net.h` (syscalls + read buffers): needs Raw, extern structs, errno, thread-locals.
2. Channels, `shared`, and the timer heap: need Raw, atomics, and `raw.put`/`take`.
3. The scheduler (run queues, stealing, the poller loop, `tern_arun`): needs everything,
   plus the stack intrinsics.
4. The web server's HTTP parser and router (in C today for speed): only if Tern-written
   versions match its speed in `bench/web2`.

## Checks

- Every rule in "Who may use it" gets a `tests/reject/unsafe_*.tn` test.
- The ported runtime passes `tests/run/tasks_*.tn`, `net_*.tn`, and `web_*.tn`.
- `bench/async/run.py` and `bench/web2` show no slowdown against the C versions (the same
  machine code is the target; anything slower is a compiler bug to fix).
