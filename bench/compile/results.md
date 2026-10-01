# Compile speed: Tern vs Go vs Rust

`bin/tern run bench/compile/run.tn [-- EDITS]` builds the same web service in each language
(`examples/shop`, and its ports `bench/shop/go` and `bench/shop/rust`: a JSON API on
PostgreSQL and Redis, ~250-450 lines each) from a fresh copy: first a cold build with empty
build caches (Go's `GOCACHE`, cargo's target directory, Tern's `TERN_CACHE`; dependency
sources already downloaded), then EDITS builds, each after changing one string in a request
handler: the loop a developer (or an agent) runs.

2026-10-01, Apple M4 Pro (14 cores), macOS, load average 8-14 during the run; Tern at
9887e02.

| build | cold (empty build caches) | after an edit: wall, median of 5 | CPU per edit |
|---|---:|---:|---:|
| Tern  `tern build` | **2.35 s** | **0.87 s** | 3.07 s |
| Go    `go build` | 12.62 s | 2.65 s | 3.49 s |
| Rust  `cargo build --release` | 41.12 s | 24.70 s | 23.53 s |
| Rust  `cargo build` (debug) | 13.63 s | 0.92 s | **2.05 s** |

- `tern build` is a release build (`-O3`, ThinLTO across units). After an edit it recompiles
  the ~100 KB unit holding the changed function; the declarations every unit shares come
  from a precompiled header, and every other unit's object (and its ThinLTO code) from the
  build cache. Cold, it compiles the runtime (2.3 s, the critical path; cached per feature
  set for every later program) while the program's units compile beside it.
- Go compiles its standard library and dependencies cold (12.6 s), then relinks its 24 MB
  binary on every edit. Rust's debug build is quick to rebuild because it doesn't optimize
  (it uses the least CPU per edit); its release build recompiles the whole crate.
- A bigger program (strata, ~7 MB of generated C): a one-line edit then `tern build` takes
  ~3.5 s, and `tern run`'s build ~1.1 s (run and test link without ThinLTO).
