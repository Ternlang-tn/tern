# Tern vs Rust: WebAssembly, the C boundary, closures

`tern run bench/platforms.tn`. Apple M4 Pro (14 cores), macOS, 2026-09-28 08:44-08:56, load
average 5.8 at the start. The compiler was rebuilt at about 08:54, during the ffi and closures
sections (HEAD 2fa4b11 plus working-tree changes). Tern and Rust runs are interleaved; each cell
is the median, after one warm-up run of each.

About binary-trees on wasm:
- The Rust programs use wasi-libc's default `malloc` (dlmalloc) unless they say mimalloc.
- **Single-threaded wasm: Rust + mimalloc wins binary-trees** (2.84s vs Tern's 3.75s). Tern's
  allocator beats Rust's default one on wasm (1.64x), but not mimalloc.
- **Threaded wasm: Tern wins against Rust + mimalloc** (0.48s vs 0.63s).
- The "default allocator" threaded row was 297x (now 416x). That isn't a language result:
  wasi-libc's dlmalloc is behind one global lock, and 14 threads spend almost all their time
  waiting for it. It's kept to show what the default costs, and runs only twice.
- mimalloc is a C library, compiled for wasm with the wasm C toolchain (see
  `rust_wasm/Cargo.toml`).

## WebAssembly (wasm32-wasip1, wasmtime)  (median of 5 runs)

| benchmark | Tern | Rust | Tern vs Rust | Tern RAM | Rust RAM | Tern size | Rust size |
|---|---:|---:|---:|---:|---:|---:|---:|
| fib | 1830ms | 1824ms | 1.00x slower | 9MB | 9MB | 33 KB | 109 KB |
| nbody | 1473ms | 1407ms | 1.05x slower | 9MB | 9MB | 44 KB | 75 KB |
| sieve | 735ms | 773ms | 1.05x faster | 33MB | 199MB | 33 KB | 49 KB |
| tasks | 377ms | 382ms | 1.01x faster | 24MB | 25MB | 35 KB | 110 KB |
| trees (Rust default allocator) | 3660ms | 5989ms | 1.64x faster | 73MB | 73MB | 38 KB | 113 KB |
| trees (Rust + mimalloc) | 3751ms | 2838ms | 1.32x slower | 73MB | 43MB | 38 KB | 226 KB |

## Threaded WebAssembly (wasm32-wasip1-threads, Node, 14 threads)  (median of 5 runs)

| benchmark | Tern | Rust | Tern vs Rust | Tern RAM | Rust RAM | Tern size | Rust size |
|---|---:|---:|---:|---:|---:|---:|---:|
| fib | 227ms | 223ms | 1.02x slower | 148MB | 149MB | 51 KB | 124 KB |
| tasks | 118ms | 118ms | 1.00x slower | 164MB | 163MB | 54 KB | 125 KB |
| trees (Rust + mimalloc) | 482ms | 630ms | 1.31x faster | 213MB | 199MB | 56 KB | 242 KB |
| trees (Rust default allocator: an allocator artifact, 2 runs) | 512ms | 212885ms | 415.84x faster | 213MB | 233MB | 56 KB | 128 KB |

## The C boundary (native)  (median of 5 runs)

| benchmark | Tern | Rust | Tern vs Rust | Tern RAM | Rust RAM | Tern size | Rust size |
|---|---:|---:|---:|---:|---:|---:|---:|
| calling C: 200M calls + 5M string args | 217ms | 261ms | 1.20x faster | 2MB | 2MB | - | - |
| called from C: 200M calls + 2M string calls | 369ms | 449ms | 1.22x faster | 2MB | 1MB | - | - |

## Closures: map / filter / sort_by over 2M structs + 50M closure calls (native)  (median of 5 runs)

| benchmark | Tern | Rust | Tern vs Rust | Tern RAM | Rust RAM | Tern size | Rust size |
|---|---:|---:|---:|---:|---:|---:|---:|
| closures | 195ms | 215ms | 1.10x faster | 94MB | 103MB | - | - |
