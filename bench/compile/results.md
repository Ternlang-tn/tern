# Compile speed: Tern vs Go vs Rust

`bin/tern run bench/compile/run.tn [-- EDITS]` builds the same web service in each language
(`examples/shop`, and its ports `bench/shop/go` and `bench/shop/rust`: a JSON API on
PostgreSQL and Redis, ~250-450 lines each) from a fresh copy: first a cold build with empty
build caches (Go's `GOCACHE`, cargo's target directory, Tern's `TERN_CACHE`; dependency
sources already downloaded), then EDITS builds, each after changing one string in a request
handler: the loop a developer (or an agent) runs.

2026-10-01, Apple M4 Pro (14 cores), macOS, load average 13-20 during the run; Tern at
ade8e10 (the runtime compiles in 8 parts at once).

| build | cold (empty build caches) | after an edit: wall, median of 5 | CPU per edit |
|---|---:|---:|---:|
| Tern  `tern build` | **1.67 s** | **0.67 s** | 2.78 s |
| Go    `go build` | 9.69 s | 2.54 s | 3.29 s |
| Rust  `cargo build --release` | 44.92 s | 26.36 s | 24.79 s |
| Rust  `cargo build` (debug) | 16.90 s | 0.94 s | **1.90 s** |

- `tern build` is a release build (`-O3`, ThinLTO across units). After an edit it recompiles
  the ~100 KB unit holding the changed function; the declarations every unit shares come
  from a precompiled header, and every other unit's object (and its ThinLTO code) from the
  build cache. Cold, it compiles the runtime in 8 parts at once (it was 2.3 s on one core; the
  parts are cached per feature set for every later program) beside the program's units.
- Go compiles its standard library and dependencies cold (12.6 s), then relinks its 24 MB
  binary on every edit. Rust's debug build is quick to rebuild because it doesn't optimize
  (it uses the least CPU per edit); its release build recompiles the whole crate.
- A bigger program (strata, ~7 MB of generated C): a one-line edit then `tern build` takes
  ~3.5 s, and `tern run`'s build ~1.1 s (run and test link without ThinLTO).
