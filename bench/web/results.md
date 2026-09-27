# Web benchmark (Apple M4 Pro, 14 cores; load generator: 128 keep-alive connections, 5s per route)

## 8 server threads, load generator on 6 cores (the load generator is the limit here)
| server | plaintext | json | users/{id} | idle RAM | RAM under load | binary |
|---|---:|---:|---:|---:|---:|---:|
| Tern | 164,500 req/s (p99 885.875µs) | 164,217 req/s (p99 888.209µs) | 162,907 req/s (p99 884.792µs) | 2.1 MB | 7.0 MB | 69 KB |
| Go net/http | 152,549 req/s (p99 1.905583ms) | 152,473 req/s (p99 1.985416ms) | 152,207 req/s (p99 1.9805ms) | 10.5 MB | 22.0 MB | 7.6 MB |
| Rust axum | 161,752 req/s (p99 959.459µs) | 162,989 req/s (p99 959.083µs) | 162,699 req/s (p99 953.333µs) | 2.6 MB | 10.2 MB | 834 KB |

## 1 server thread, load generator on 10 cores (the server is the limit)
| server | plaintext | json | users/{id} | idle RAM | RAM under load | binary |
|---|---:|---:|---:|---:|---:|---:|
| Tern | 170,905 req/s (p99 847µs) | 169,216 req/s (p99 855.875µs) | 166,741 req/s (p99 873.417µs) | 1.9 MB | 3.5 MB | 69 KB |
| Go net/http | 123,340 req/s (p99 1.773459ms) | 122,015 req/s (p99 1.824083ms) | 119,002 req/s (p99 1.868833ms) | 10.2 MB | 17.2 MB | 7.6 MB |
| Rust axum | 151,773 req/s (p99 974.458µs) | 150,167 req/s (p99 980.542µs) | 144,548 req/s (p99 1.018ms) | 2.5 MB | 8.1 MB | 834 KB |
