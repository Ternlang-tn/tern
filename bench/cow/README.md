# Copy-on-write benchmark

Tern's arrays and maps are values: `ring[k] = state` keeps a snapshot, and the copy happens
lazily, when `state` is next written. This benchmark keeps snapshots of a big value while
changing it, the workload where copy-on-write costs the most, and compares it with the same
program in Go and Rust.

- **flat**: 200,000 ints. Each of 2,000 steps makes 16 random writes, then keeps a
  snapshot in a ring of 8. Every step copies the whole array (in every language).
- **rows**: a 1000 x 1000 grid (`[[int]]`). Each of 2,000 steps writes one cell, then keeps
  a snapshot. Tern copies the outer array (1,000 row references) and the one row written;
  a deep copy copies all 1,000,000 ints.
- **map**: a 100,000-entry `{int: int}`. Each of 300 steps updates 16 entries, then keeps a
  snapshot in a ring of 4. Every step copies the whole map.

The rows:

- **Tern**: `cow.tn`, the obvious code: `ring[step % 8] = state`.
- **Go**: an explicit copy per snapshot (`slices.Clone`, a row-by-row deep copy, `maps.Clone`),
  since Go slices and maps are shared, not copied, by assignment.
- **Rust .clone()**: the obvious Rust, `ring[i] = state.clone()`.
- **Rust Rc::make_mut**: structural sharing written by hand (`Rc<Vec<Rc<Vec<i64>>>>` for the
  grid), which copies only what is written, like Tern.
- **Rust IndexMap** (map only): Tern's maps keep insertion order, like Python's dicts;
  `indexmap` is the Rust map with the same layout and guarantee (`HashMap` has neither).

Rust uses mimalloc and FxHash (rustc-hash), as elsewhere in bench/: Tern has its own
allocator, and std's SipHash would make Rust's maps look slower than they are.

```text
bin/tern run bench/cow/run.tn                 # builds all three, RUNS=7 for more runs
bin/tern run bench/cow/run.tn -- --no-build rows
TERN_STATS=1 bench/cow/bin/tern_cow rows      # counts the copy-on-write copies: 2 per step
```

## Results

Apple M-series (14 cores), macOS, load average 10 to 13 from other jobs; median of 7
interleaved runs. Instructions retired (from `/usr/bin/time -l`) don't depend on the load.

| flat | median | vs Tern | peak RAM | instructions |
|---|---:|---:|---:|---:|
| Tern | 46 ms | 1.00x | 15 MB | 0.64 G |
| Go, explicit copy | 78 ms | 1.70x | 61 MB | 0.89 G |
| Rust .clone() | 45 ms | 0.98x | 17 MB | 0.65 G |
| Rust Rc::make_mut | 46 ms | 1.00x | 16 MB | 0.65 G |

| rows | median | vs Tern | peak RAM | instructions |
|---|---:|---:|---:|---:|
| Tern | 14 ms | 1.00x | 19 MB | 0.17 G |
| Go, explicit copy | 1532 ms | 113x | 172 MB | 10.77 G |
| Rust .clone() | 752 ms | 55.5x | 96 MB | 5.27 G |
| Rust Rc::make_mut | 11 ms | 0.85x | 10 MB | 0.15 G |

| map | median | vs Tern | peak RAM | instructions |
|---|---:|---:|---:|---:|
| Tern | 21 ms | 1.00x | 23 MB | 0.24 G |
| Go, explicit copy | 47 ms | 2.25x | 48 MB | 0.82 G |
| Rust HashMap .clone() | 14 ms | 0.68x | 18 MB | 0.17 G |
| Rust Rc::make_mut | 14 ms | 0.67x | 17 MB | 0.17 G |
| Rust IndexMap .clone() (ordered) | 51 ms | 2.44x | 34 MB | 0.56 G |

All rows print the same checksums (1026746994, 63309432, 80007962967).

- **A whole copy costs what Rust's `clone()` costs** (flat: same instructions and time).
  When every snapshot needs a full copy, value semantics add nothing.
- **Nested values copy only the path written.** For the grid, Tern is 55x faster than the
  obvious Rust and 113x faster than Go, because `.clone()` and Go's copy are deep. Rust
  written with `Rc::make_mut` does the same work and is 1.2x faster: its reference counts
  are plain increments, where Tern's are atomic (any value can be handed to another
  thread). Rust with `Arc` instead of `Rc` takes 14 ms, like Tern.
- **Maps: 2.4x faster than the ordered Rust map, 1.5x behind the unordered one.** Tern's
  map, like `IndexMap` and Python's dict, keeps entries in insertion order plus a hash
  index, and stores each entry's hash: a copy moves 3.4MB here, a `HashMap`'s 2.2MB. The
  copy is a `memcpy` either way, so the difference is those bytes.

## What this benchmark fixed

The first run (same machine, similar load) had Tern losing on all three:

| | flat | rows | map |
|---|---:|---:|---:|
| Tern before | 185 ms, 2.48 G instructions | 28 ms | 165 ms, 1.32 G instructions |
| Tern after | 46 ms, 0.64 G | 14 ms | 21 ms, 0.24 G |

- **Freed big blocks gave their pages back to the OS at once**, so every snapshot's copy
  faulted in 1.6MB of fresh pages (194,000 page faults and 0.13 s of system time in flat).
  Now the last 8 freed big blocks (up to 64MB) stay resident and are reused first; a block
  leaving that list gives its pages back as before (runtime/memory.h, `tern_warm`).
- **A map copy rebuilt the hash index entry by entry.** When the map has no deleted
  entries, the copy is now two `memcpy`s of the same-sized table (cgen_types.tn, `_copy`).
- **Every row's reference count landed in the same few cache sets.** A 1000-int row is an
  8KB block, and fresh blocks of one size were carved exactly 8KB apart, so the counts
  (at the start of each block) all mapped to the same cache sets and evicted one another
  whenever the outer array was copied or freed. Fresh big blocks now start 0 to 15 cache
  lines apart, round robin (cache coloring, at most a sixteenth of the block;
  runtime/memory.h, `tern_big_alloc`). That halved the grid's time. Rust has the same
  problem when the count sits beside the data: `Rc<[i64; 1000]>` took 31 ms.

The main compute benchmarks (bench/tern) retire the same instructions before and after
each change (within 0.4%; fib's count varies run to run with the scheduler), with the same
peak memory.
