
## WebAssembly (wasm32-wasip1, wasmtime)  (median of 5 runs)

| benchmark | Tern | Rust | Tern vs Rust | Tern RAM | Rust RAM | Tern size | Rust size |
|---|---:|---:|---:|---:|---:|---:|---:|
| fib | 1836ms | 1838ms | 1.00x faster | 9MB | 9MB | 32 KB | 109 KB |
| nbody | 1478ms | 1405ms | 1.05x slower | 9MB | 9MB | 44 KB | 75 KB |
| sieve | 756ms | 786ms | 1.04x faster | 33MB | 199MB | 33 KB | 49 KB |
| tasks | 386ms | 391ms | 1.01x faster | 24MB | 25MB | 35 KB | 110 KB |
| trees | 3782ms | 6102ms | 1.61x faster | 73MB | 73MB | 37 KB | 113 KB |

## Threaded WebAssembly (wasm32-wasip1-threads, Node, 14 threads)  (median of 5 runs)

| benchmark | Tern | Rust | Tern vs Rust | Tern RAM | Rust RAM | Tern size | Rust size |
|---|---:|---:|---:|---:|---:|---:|---:|
| fib | 210ms | 217ms | 1.04x faster | 148MB | 148MB | 50 KB | 124 KB |
| tasks | 120ms | 121ms | 1.01x faster | 163MB | 164MB | 52 KB | 125 KB |
| trees | 505ms | 150058ms | 297.43x faster | 213MB | 225MB | 55 KB | 128 KB |

## The C boundary (native)  (median of 5 runs)

| benchmark | Tern | Rust | Tern vs Rust | Tern RAM | Rust RAM | Tern size | Rust size |
|---|---:|---:|---:|---:|---:|---:|---:|
| calling C: 200M calls + 5M string args | 239ms | 279ms | 1.17x faster | 2MB | 2MB | - | - |
| called from C: 200M calls + 2M string calls | 527ms | 539ms | 1.02x faster | 2MB | 1MB | - | - |

## Closures: map / filter / sort_by over 2M structs + 50M closure calls (native)  (median of 5 runs)

| benchmark | Tern | Rust | Tern vs Rust | Tern RAM | Rust RAM | Tern size | Rust size |
|---|---:|---:|---:|---:|---:|---:|---:|
| closures | 221ms | 245ms | 1.11x faster | 94MB | 105MB | - | - |
