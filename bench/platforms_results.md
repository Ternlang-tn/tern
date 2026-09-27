
## WebAssembly (wasm32-wasip1, wasmtime)  (median of 5 runs)

| benchmark | Tern | Rust | Tern vs Rust | Tern RAM | Rust RAM | Tern size | Rust size |
|---|---:|---:|---:|---:|---:|---:|---:|
| fib | 1731ms | 1746ms | 1.01x faster | 9MB | 9MB | 32 KB | 109 KB |
| nbody | 1417ms | 1357ms | 1.04x slower | 9MB | 9MB | 44 KB | 75 KB |
| sieve | 690ms | 747ms | 1.08x faster | 33MB | 199MB | 33 KB | 49 KB |
| tasks | 351ms | 357ms | 1.02x faster | 24MB | 25MB | 35 KB | 110 KB |
| trees | 3612ms | 5948ms | 1.65x faster | 73MB | 73MB | 37 KB | 113 KB |

## The C boundary (native)  (median of 5 runs)

| benchmark | Tern | Rust | Tern vs Rust | Tern RAM | Rust RAM | Tern size | Rust size |
|---|---:|---:|---:|---:|---:|---:|---:|
| calling C: 200M calls + 5M string args | 204ms | 247ms | 1.21x faster | 2MB | 2MB | - | - |
| called from C: 200M calls + 2M string calls | 398ms | 433ms | 1.09x faster | 2MB | 1MB | - | - |
