# Compute benchmarks: Tern vs Go vs Rust

`tern run bench/run.tn` builds each benchmark in all three languages, checks that they print the
same answer, and runs them interleaved (Tern, Go, Rust, Tern, ...) so background load hits them
alike. Each row shows the best and median of 7 runs and the peak RSS; "vs Tern" compares medians.
Tern is built with `--native` and Rust with `-C target-cpu=native`.

Fairness notes:
- **sieve**: Tern's `[bool]` is a bit vector (8 flags per byte). "Rust Vec<bool>" is the
  idiomatic Rust (one byte per flag, 8x the memory). "Rust bit vector" is the like-for-like
  layout, hand-rolled over `Vec<u64>`.
- **trees**: Tern ships its own allocator, so the fair Rust row is **Rust + mimalloc**, a
  drop-in allocator many Rust projects use. The system-malloc row is shown for reference.
- An earlier version of this table had a "Rust (length hidden)" n-body row that hid the array
  length from LLVM. It measured nothing a Rust programmer would write, so it's gone.

Apple M4 Pro (14 cores), macOS, 2026-09-28 09:49. Load average 3.7 at the start and 12.1 at
the end (another session's work rose during the trees rows). Compiler: `bin/tern` (tern
0.1.0) installed 09:38, unchanged during the run (mtime checked before and after): HEAD
2fa4b11 plus uncommitted working-tree changes (`git status --short` md5 e976ba2b), with
the n-body fix (names-only call-stack table) and unwinding on. The instructions column is
retired instructions from `/usr/bin/time -l`, which doesn't depend on machine load.

An 08:21 run with the previous compiler had n-body at 1661 ms (24.3G instructions): its
call-stack table took every function's address, which kept clang from unrolling `advance`.
That's fixed here: 12.0G instructions against Rust's 10.5G, and Rust is 6% faster.

The fib and nbody tables below are from a later run (16:5x, load 6.2): n-body with
`-ffp-contract=fast` (8.86G instructions, now 9% ahead of Rust; see bench/float/README.md), and
fib with the lock-free Chase-Lev scheduler (a tie with rayon).

load average 3.7 on 14 cores; best and median of 7 interleaved runs

## Re-run 2026-10-02 (load average 2.7 -> 4.1; medians of 5 interleaved runs)

After the split, map, allocator and f-string work of 2026-10-02 (HEAD 575bdeb). Tern leads or
ties Rust on every benchmark and leads Go on every one:

| | Tern | best Rust | Go |
|---|---|---|---|
| tasks | 25 ms | 25 ms (rayon) | 36 ms (batched) |
| fib | 114 ms | 115 ms (rayon::join) | 168 ms |
| nbody | **896 ms** | 982 ms | 2,671 ms |
| sieve | **229 ms**, 25 MB | 642 ms (Vec<bool>, 192 MB) | 723 ms |
| trees | **326 ms**, 99 MB | 343 ms, **96 MB** (mimalloc) | 1,559 ms, 166 MB |
| words | **122 ms**, 40 MB | 166 ms, 40 MB (foldhash) | 207 ms, 199 MB |
| lines | **118 ms**, 55 MB | 192 ms, 57 MB | 370 ms, 257 MB |
| intmap | **69 ms**, 67 MB | 106 ms, 142 MB (foldhash) | 621 ms, 121 MB |
| sort | **169 ms**, 118 MB | 255 ms, 189 MB | 1,870 ms, 167 MB |
| json | **172 ms**, 107 MB | 249 ms, 194 MB (serde) | 809 ms, 303 MB |

The one row where Rust uses less of anything is trees' memory (96 vs 99 MB: Tern's 64-bit
references, see below). `--portable` builds (the heap through thread-local storage, for
embedding) are within 0-12% of the default ones.

## Check 2026-12-23 (90563c9; load average 16.0 -> 9.1; medians of 7 interleaved runs)

The machine was busier than on 2026-10-02, and all three languages ran slower, so compare the
columns, not the dates. The table above stays the reference until a quiet run replaces it.

| | Tern | best Rust | Go |
|---|---|---|---|
| tasks | 39 ms | **37 ms** (rayon) | 55 ms (batched) |
| fib | 154 ms | 159 ms (rayon::join) | 251 ms |
| nbody | **1,021 ms** | 1,124 ms | 3,027 ms |
| sieve | **283 ms** | 714 ms (Vec<bool>) | 789 ms |
| trees | 383 ms | 392 ms (mimalloc) | 1,669 ms |
| words | **119 ms** | 181 ms (foldhash) | 220 ms |
| lines | **120 ms** | 194 ms | 381 ms |
| intmap | **110 ms** | 128 ms (foldhash) | 768 ms |
| sort | **238 ms** | 326 ms | 1,983 ms |
| json | **160 ms** | 257 ms (serde) | 834 ms |

intmap looked like a regression (69 ms before). It isn't one: the compiler and runtime of
2026-10-02 (d186672), built and run in turn with today's, take the same time (0.11 s, 0.43 G
cycles against 0.44 G). The same comparison found splitting into an array
7-8% slower on lines and 3% on words (bench/std strings): since 0a52b73 (2026-10-05), which fixed
a size-class bug by comparing a rounded size on every allocation. The limit is a constant again,
with the same answer: about +6% on lines and +2% on words over 53 paired runs, and loops over
pieces 1-2% slower. Flag parsing is 5% slower than when it landed (6088e4b), after 2026-10-12, not yet
explained. Splitting words in a loop is twice as fast.

## 64-bit references (2026-09-29)

Stored references (inside arrays, structs, maps) went from 32-bit offsets in 8-byte units
(a 32GB heap ceiling) to 64-bit offsets, and the heap now maps more address space as it
fills, so it grows as far as the machine allows, as Go's and Rust's do. Same compiler and
runtime, measured both ways (best of 3, interleaved; load average 45; peak memory footprint):

| | instructions | cycles | memory, 32-bit -> 64-bit | Rust | Go |
|---|---:|---:|---:|---:|---:|
| trees | +3.5% | +4% | 70 -> **104 MB** | 100 MB mimalloc, 68 MB system malloc (2.7x slower) | 185 MB |
| json | 0% | noise | 99 -> **119 MB** | 185 MB | 269 MB |
| words, intmap, sort, lines, sieve, tasks, fib, nbody | within 1.4% | noise | unchanged | | |

The cost is 4 bytes per stored reference: nothing for numbers, strings, or scalar arrays, and
the most for many small linked objects. A tree node here is an 8-byte header plus two
references, 24 bytes against Rust's 16 (`Box<[Tree; 2]>`, no header), so trees went from a
memory win over Rust to 4% behind Rust + mimalloc (still 1.3x faster, and 1.8x less memory
than Go). The tables below are from before the change. Reserving a terabyte-sized region up
front instead of mapping more as needed cost every program ~0.13G instructions of kernel work
at start and exit; the region stays 32GB.

## 4-byte size classes (2026-09-29)

Small blocks now come in classes 4 bytes apart (`TERN_GRAN`, runtime/memory.h), not 8. Strings,
and arrays of elements aligned to 4 or less, round up to 4 bytes; everything else still rounds to
8, so its contents stay aligned. A 12-byte string is a 20-byte block, not 24. On one thread,
same source measured both ways:

| | instructions | peak memory |
|---|---:|---:|
| 2M short strings | +0.9% | 65.6 -> **57.7 MB** (-12%) |
| json | +1.1% | -1.9% |
| the other guard programs | within 1.6% | unchanged |

Wasm keeps 8-byte classes: its compact references count in 8-byte units, so a block has to
start 8-aligned there.

## tasks

| implementation                 |      best |    median |  vs Tern |  peak RAM | instructions |
|--------------------------------|----------:|----------:|---------:|----------:|-------------:|
| Tern  parallel for             |      24ms |      25ms |    1.00x |      18MB |        2.01G |
| Tern  --portable (TLS heap)    |      24ms |      24ms |    0.98x |      17MB |        2.01G |
| Go    goroutine per item       |     418ms |     444ms |   17.91x |      41MB |        8.12G |
| Go    batched goroutines       |      34ms |      35ms |    1.43x |      21MB |        2.01G |
| Rust  rayon par_iter           |      24ms |      24ms |    0.99x |      18MB |        2.00G |
| Rust  std scoped threads       |      28ms |      31ms |    1.25x |      17MB |        1.99G |

answer: 277182223

## fib

| implementation                 |      best |    median |  vs Tern |  peak RAM | instructions |
|--------------------------------|----------:|----------:|---------:|----------:|-------------:|
| Tern  nested parallel:         |     116ms |     118ms |    1.00x |       3MB |       21.21G |
| Tern  --portable (TLS heap)    |     113ms |     126ms |    1.07x |       2MB |       21.21G |
| Go    goroutine + WaitGroup    |     192ms |     196ms |    1.66x |      46MB |       36.24G |
| Rust  rayon::join              |     111ms |     116ms |    0.98x |       2MB |       20.49G |

answer: 701408733

## nbody

| implementation                 |      best |    median |  vs Tern |  peak RAM | instructions |
|--------------------------------|----------:|----------:|---------:|----------:|-------------:|
| Tern                           |     986ms |    1003ms |    1.00x |       2MB |        8.86G |
| Tern  --portable (TLS heap)    |     985ms |    1000ms |    1.00x |       2MB |        8.87G |
| Go                             |    2898ms |    2956ms |    2.95x |       4MB |       28.18G |
| Rust                           |    1078ms |    1094ms |    1.09x |       1MB |       10.47G |

answer: -0.16905990680229785

## sieve

| implementation                 |      best |    median |  vs Tern |  peak RAM | instructions |
|--------------------------------|----------:|----------:|---------:|----------:|-------------:|
| Tern                           |     638ms |     666ms |    1.00x |      25MB |        5.35G |
| Tern  --portable (TLS heap)    |     653ms |     672ms |    1.01x |      25MB |        5.35G |
| Go                             |     745ms |     767ms |    1.15x |     196MB |        4.81G |
| Rust  Vec<bool>                |     673ms |     685ms |    1.03x |     192MB |        1.09G |
| Rust  bit vector (Vec<u64>)    |     709ms |     745ms |    1.12x |      25MB |        7.37G |

answer: 11078937

## trees

| implementation                 |      best |    median |  vs Tern |  peak RAM | instructions |
|--------------------------------|----------:|----------:|---------:|----------:|-------------:|
| Tern                           |     289ms |     297ms |    1.00x |      67MB |       35.91G |
| Tern  --portable (TLS heap)    |     329ms |     351ms |    1.18x |      66MB |       46.91G |
| Go                             |    1583ms |    1735ms |    5.83x |     178MB |      192.44G |
| Rust  + mimalloc               |     354ms |     392ms |    1.32x |      96MB |       41.21G |
| Rust  system malloc            |     777ms |     853ms |    2.87x |      75MB |      113.63G |

answer: long lived tree of depth 21 check: 4194303

load average at the end: 12.1

## Big maps (2026-10-02)

`bench/maps`: 2M entries of four shapes, inserted then all looked up, in Tern and in Rust
(std `HashMap` with foldhash). Best of 2, macOS, M4 Pro:

| 2M entries | Tern | Rust + foldhash |
|---|---|---|
| `{str: int}` (`"user_123456"` keys) | **0.15 s, 95 MB** (was 116) | 0.58 s, 343 MB |
| `{int: str}` | **0.07 s, 95 MB** | 0.18 s, 327 MB |
| `{str: str}` | **0.17 s, 125 MB** (was 164) | 0.66 s, 477 MB |
| `{int: P}` (a struct of two floats) | **0.03 s, 74 MB** | 0.06 s, 212 MB |

Tern's entries are 16-24 bytes plus a 4-byte index slot and grow without keeping the old
table around; a Rust `String` key or value is 24 bytes plus its own allocation, and the
growth by doubling holds the old table while it copies (macOS malloc then keeps the freed
memory resident). bench/tern/intmap: Tern 0.07 s, 69 MB vs 0.10 s, 142 MB.

Later the same day (367647b, 44c97cc, b2e62eb): `{str: V}` entries no longer store the key's
hash (16 bytes, as `{int: V}`'s), a key inserted with spare capacity is stored at its own size,
outgrown map tables give their pages back at once, and `sort_by` of a temporary sorts it in
place; then (a07f0f5, 1804f4a) size classes' first blocks share pages, f-strings start at their
estimated size and strings built by += at 8 bytes. bench/tern/words, the one map benchmark
where Rust used less memory: peak RSS 42,576 -> 41,360 KB (Rust + foldhash 41,280, 0.2% less:
its map's keys are `&str` slices of the 37.5 MB text, where Tern's map owns a copy of each of
the 20,000 words, and an empty Tern program's footprint is ~128 KB above an empty Rust one's),
and 0.12 s vs Rust's 0.16 s. bench/tern/sort: -10% instructions from the f-string sizing.

## words and intmap (2026-09-29 06:38, load average 29.7 → 27.7; best and median of 9 interleaved runs)

Measured after map lookups started checking 8 index slots with one vector compare
(`tern_ix_first` in runtime/arrays.h, `_find`/`_link` in compiler/codegen/cgen_types.tn).
Before that, intmap was about 20% behind Rust + foldhash: the probe loop's exit branch
waited on the index load (a cache miss in a 2M-key map), and each mispredict threw away
the lookups the core had started behind it. Instructions went up (0.72G → 0.91G) while
time went down by 1.3-1.5x against the previous compiler in every interleaved run. At this
load the absolute numbers move around by ±20%; the order held in every run.

### words

| implementation                 |      best |    median |  vs Tern |  peak RAM | instructions |
|--------------------------------|----------:|----------:|---------:|----------:|-------------:|
| Tern                           |     132ms |     133ms |    1.00x |      42MB |        1.60G |
| Tern  --portable (TLS heap)    |     134ms |     136ms |    1.02x |      42MB |        1.61G |
| Go                             |     215ms |     224ms |    1.68x |     199MB |        3.26G |
| Rust  std HashMap              |     207ms |     208ms |    1.56x |      42MB |        2.16G |
| Rust  + foldhash               |     176ms |     180ms |    1.35x |      42MB |        1.53G |

answer: 19727 37492219

### intmap

| implementation                 |      best |    median |  vs Tern |  peak RAM | instructions |
|--------------------------------|----------:|----------:|---------:|----------:|-------------:|
| Tern                           |     103ms |     122ms |    1.00x |      69MB |        0.91G |
| Tern  --portable (TLS heap)    |     108ms |     118ms |    0.96x |      69MB |        0.83G |
| Go                             |     760ms |     773ms |    6.34x |     121MB |        3.04G |
| Rust  std HashMap              |     265ms |     273ms |    2.24x |     142MB |        1.24G |
| Rust  + foldhash               |     122ms |     126ms |    1.03x |     142MB |        0.63G |

answer: 999998 6000000 498998294

## http client (2026-10-12: http.fetch is Tern, was C in runtime/web.h)

The client process only (best of 3; the server is the same build each time), keep-alive
connections from the pool, to 127.0.0.1:

| | C | Tern |
|---|---:|---:|
| 20,000 GETs of a small JSON body, one task | 1.46G instr, 0.56G cycles | **1.39G, 0.52G** |
| 3,000 GETs of a 64 KB body | 0.40G, 0.17G | **0.37G, 0.14G** |
| 8 tasks x 5,000 GETs (4 threads) | 2.73G, 1.69G | **2.59G, 1.50G** |
| https: 3,000 small GETs | 0.69G, 0.19G | **0.67G, 0.18G** |
| https: 3,000 GETs of 64 KB | 1.51G, 0.45G | 1.51G, 0.44G |
| https: 8 tasks x 1,000 small GETs | 1.09G, 0.53G | **1.05G, 0.48G** |

A body with a Content-Length is read straight into a string of that size (one allocation),
and reads wait only when the socket has nothing (net.refill_within), as the C did.

## http request lookups (2026-10-12: Tern, were C in runtime/http_text.h)

A request with 12 headers, 6 query parameters and 5 cookies; 1M rounds of each row, cycles
(best of 5, one thread). Header, query and cookie lookups find their delimiters 16 bytes at a
time instead of calling memchr per line or pair.

| row | C | Tern |
|---|---:|---:|
| 3 header lookups | 0.505G | **0.331G** |
| 4 query lookups | 0.599G | **0.452G** |
| 2 cookie lookups | 0.809G | **0.410G** |
| queries() + headers() | 3.195G | **2.868G** |
| url_encode | 0.338G | **0.183G** |
| param + params() | 0.146G | 0.148G |
| all of them | 5.673G | **4.409G** |

## json (2026-10-12: the encoders and decoders are Tern, were generated C)

bench/tern/json.tn (encode + decode 300k structs, 3 times), best of 5, one thread:

| | instructions | cycles | peak RSS |
|---|---:|---:|---:|
| **Tern** | **3.74G** | **0.66G** | **106.8 MB** |
| Tern, the C codecs before | 4.22G | 0.73G | 106.8 MB |
| Rust (serde_json) | 5.20G | 1.14G | 178.3 MB |
| Go (encoding/json) | 20.58G | 4.21G | 261.9 MB |

Decoding alone runs 13% fewer instructions and 15% fewer cycles than the C did: keys are
compared in place (16 bytes at once, no string per key), numbers parse in one pass (strtod
only for long or extreme ones), and short arrays wait in locals so they're made once at their size.

## lines, sort, json (2026-09-29 11:25, 64-bit references; load average 105 → 85, so wall times are noise; instructions retired and peak RAM are load-independent)

| benchmark | Tern | Rust | Go |
|---|---:|---:|---:|
| lines | **3.37G instr, 55 MB** | 4.53G, 57 MB | 8.39G, 226 MB |
| sort (stable sort_by) | **1.23G instr, 118 MB** | 3.59G, 191 MB | 37.61G, 167 MB |
| json (encode + decode 300k structs, 3x) | **4.26G instr, 110 MB** | 5.39G, 196 MB (serde_json) | 20.98G, 280 MB |

json's 110 MB includes decoded arrays built at their exact size (a 16-element stack buffer,
then `_fit`): 119 MB before, where decoded `[str]` fields kept the slack of growing by doubling.
