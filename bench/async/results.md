# tasks and channels: best / median of 7 runs, interleaved (load average 16.3)

## spawn: spawn 1M tasks, join them all

| | best | median | peak memory |
|---|---:|---:|---:|
| Tern | **31 ms** | 94 ms | 95.3 MB |
| Rust tokio | 168 ms | 183 ms | 138.9 MB |
| Go | 335 ms | 348 ms | 182.0 MB |

## pingpong: two tasks bounce a counter 1M times over two channels

| | best | median | peak memory |
|---|---:|---:|---:|
| Tern | **139 ms** | 145 ms | 1.9 MB |
| Rust tokio | 10319 ms | 23162 ms | 2.3 MB |
| Go | 224 ms | 234 ms | 4.4 MB |

## mpsc: 8 producers x 1M messages into one channel (capacity 1024), one consumer

| | best | median | peak memory |
|---|---:|---:|---:|
| Tern | **147 ms** | 222 ms | 2.4 MB |
| Rust tokio | 1924 ms | 1951 ms | 2.4 MB |
| Go | 324 ms | 373 ms | 4.8 MB |

## timers: 100k tasks each sleep 10ms

| | best | median | peak memory |
|---|---:|---:|---:|
| Tern | **20 ms** | 21 ms | 25.7 MB |
| Rust tokio | 46 ms | 51 ms | 28.9 MB |
| Go | 105 ms | 115 ms | 129.7 MB |

## idle: 100k tasks all waiting at once (each sleeps 1s): memory per waiting task

| | best | median | peak memory |
|---|---:|---:|---:|
| Tern | **1011 ms** | 1023 ms | 25.9 MB |
| Rust tokio | 1030 ms | 1044 ms | 28.9 MB |
| Go | 1190 ms | 1212 ms | 276.3 MB |

