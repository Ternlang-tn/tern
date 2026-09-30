# Wasm workloads: Tern vs Rust vs Go

What people build with wasm, each written the ordinary way in all three languages, compiled
for `wasm32-wasip1`, and run with wasmtime. Every program makes its own input and prints one
checksum; `run.tn` checks that the three agree.

- **json**: encode 100,000 records to JSON text and decode them back, 5 times (Rust: serde_json;
  Go: encoding/json).
- **handler**: an edge function: parse one HTTP request with a JSON body, route it, answer with
  JSON. The time is almost all start-up, so module size and memory are what count.
- **vdom**: a virtual DOM: build a 2,000-item page as a tree, render it to HTML, change 10% and
  diff the two trees, 50 times.
- **text**: split 2,000,000 words, count them in a map, find the 10 most common.
- **image**: grayscale and a 3x3 box blur over a 1024x1024 RGBA image, 10 times.
- **regex**: find every email address in 2MB of text, 5 times (Rust: regex; Go: regexp).
- **base64**: encode and decode a 3MB buffer, 20 times (Rust: the base64 crate).
- **sort**: 1,000,000 records by an int key and 200,000 strings, 3 times, stable.
- **expr**: parse 200 generated arithmetic expressions (1,024 numbers each) into trees and
  evaluate them, 5 times: a parser or rules engine.

Rust uses its default wasm allocator and std's HashMap, as most Rust wasm code does.

```text
bin/tern run bench/wasm_apps/run.tn                  # RUNS=7; -- --no-build text to rerun one
```

## Results

Apple M4 Pro, macOS, wasmtime (module cache warm), median of 7 interleaved runs, load 5-7:

| workload | Tern | Rust | Go | Tern peak RAM | Rust | Go | Tern .wasm | Rust | Go |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| json | **129 ms** | 178 ms | 2183 ms | **64 MB** | **64 MB** | 259 MB | **71 KB** | 127 KB | 3110 KB |
| handler | 7 ms | **6 ms** | 20 ms | **10 MB** | **10 MB** | 33 MB | **76 KB** | 154 KB | 3129 KB |
| vdom | **21 ms** | 32 ms | 159 ms | **10 MB** | 11 MB | 35 MB | **53 KB** | 56 KB | 2466 KB |
| text | **56 ms** | **56 ms** | 282 ms | **30 MB** | 38 MB | 104 MB | **63 KB** | 82 KB | 2511 KB |
| image | **16 ms** | 30 ms | 85 ms | **15 MB** | **15 MB** | 35 MB | **49 KB** | 50 KB | 2430 KB |
| regex | **27 ms** | 33 ms | 941 ms | **25 MB** | 26 MB | 46 MB | **114 KB** | 1171 KB | 2995 KB |
| base64 | **57 ms** | 59 ms | 127 ms | **18 MB** | **18 MB** | 43 MB | **41 KB** | 62 KB | 2448 KB |
| sort | **53 ms** | 171 ms | 9854 ms | 54 MB | **52 MB** | 98 MB | **58 KB** | 69 KB | 2513 KB |
| expr | **44 ms** | 74 ms | 176 ms | 11 MB | **10 MB** | 34 MB | **45 KB** | 53 KB | 2435 KB |

- **Tern is fastest on seven and ties the other two** (text; the handler, whose run is
  almost all start-up, within a millisecond), from 1.5x Rust (vdom, JSON) to 3.2x (sort), and
  has the smallest modules everywhere (regex: 114 KB against 1.1 MB for Rust's regex crate).
- **Memory:** the same as Rust or less on seven; 2 MB more on sort (the string sort's
  temporary arrays) and 1 MB more on expr.
- **Go** is slowest on every workload, from 2x to 190x (sort), with 40x the module size.
- Natively the same programs favor Tern too; JSON, for example, peaks at 48MB against
  serde's 132MB.

## What this benchmark changed

The first run had Tern at 205 / 8 / 36 / 127 / 39 ms on the first five, behind Rust on all but
the handler; the last four started at 30 / 230 / 222 / 50 ms.
What closed the gaps, each change measured before it was kept:

- **Map updates:** `m[k] = m.get(k, d) + x` compiles to one hash lookup that updates the
  value in place (it was a get and a put, each hashing the key).
- **Short strings:** copies and comparisons of up to 16 bytes are inline loads and stores;
  `join` writes each piece straight into the result; `split` on a one-byte separator sizes
  its array once.
- **Appending:** `str_append_raw` copies in place when the string is its own and has room,
  with no call: JSON encoding 87 -> 33 ms, and HTML rendering in vdom about 40% faster.
- **`for w in s.split(sep)`** walks the pieces without building the array, reusing one string
  for the loop variable while nothing else keeps it (with tern-0e's loop, merged).
- **base64 decoding** reads four characters at a time through a lookup table, straight into
  the result (195 -> 23 ms; it was 3.8x slower than Rust).
- **sort_by with a string key** radix-sorts on the keys' first 8 bytes and compares whole keys
  only within runs that share them (165 -> 13 ms for 200k strings; Rust's sort takes 76 ms).
- **sort_by with a number key on elements of 16 bytes or more** sorts inside the result's own
  storage (the keys, the radix scratch, then the order all fit there before any element is
  written), so the sort allocates nothing: 66 -> 54 MB here, and 10 ms faster.
- **`byte` and `[byte]`:** a new type, one byte per element: the image filter's memory went
  from 57MB to 15MB and its time from 28 to 18 ms.
- **wasm SIMD** (`-msimd128`), with `[bool]` bit loops kept scalar (`TERN_BITLOOP`).
- **The end of `main`** exits without freeing what main still holds.
- **Growing strings:** a string that is the last block in the heap region grows in place, and
  a block a string or array outgrew doesn't stay on the warm list (words.tn: 103 -> 42MB).
  Before extending in place, a growing block now takes a freed block of the new size from the
  warm list if one is there (JSON on wasm had grown to 85MB before that).

The native compute benchmarks (bench/tern) are unchanged by all of this (within 0.2% on
instructions); the Tern compiler, a large string-heavy program, is unchanged or slightly faster.
