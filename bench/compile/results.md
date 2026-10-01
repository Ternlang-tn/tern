# Compile speed: Tern vs Go vs Rust

`bin/tern run bench/compile/run.tn [-- EDITS]` builds the same web service in each language
(`examples/shop`, and its ports `bench/shop/go` and `bench/shop/rust`: a JSON API on
PostgreSQL and Redis, ~250-450 lines each) from a fresh copy, with dependencies already
built (Go's build cache, cargo's `target/`): one first build, then EDITS builds, each after
changing one string in a request handler. That is the loop a developer (or an agent) runs.

2026-10-01, Apple M4 Pro (14 cores), macOS, load average ~11 at the end; Tern at 9887e02.

| build | first build (dependencies built) | after an edit: wall, median of 5 | CPU per edit |
|---|---:|---:|---:|
| Tern  `tern build` | 4.25 s | **0.72 s** | 2.77 s |
| Go    `go build` | **3.71 s** | 2.48 s | 3.20 s |
| Rust  `cargo build --release` | 28.35 s | 25.39 s | 24.25 s |
| Rust  `cargo build` (debug) | 16.41 s | 0.81 s | 1.82 s |

- `tern build` is a release build (`-O3`, ThinLTO across units): an edit recompiles the
  ~100 KB unit holding the changed function, the shared declarations come from a
  precompiled header, and every other unit's object (and its ThinLTO code) from the build
  cache. Go relinks its 24 MB binary every time; Rust's debug build is fast because it
  doesn't optimize, its release build recompiles the whole crate.
- The first build is ~0.5 s slower than Go's: it compiles the runtime object, the
  precompiled header and every unit once (they are cached for later builds).
- On a bigger program (strata, ~7 MB of generated C), a one-line edit then `tern build`
  takes ~3.5 s and `tern run`'s build ~1.1 s (no ThinLTO for run / test).
