
## tasks  (median of 5 runs)

| implementation                 |      time |  vs Tern |  peak RAM |
|--------------------------------|-----------:|---------:|----------:|
| Tern  parallel for             |      26ms |    1.00x |      18MB |
| Go    goroutine per item       |     433ms |   16.52x |      43MB |
| Go    batched goroutines       |      36ms |    1.39x |      21MB |
| Rust  rayon par_iter           |      26ms |    0.98x |      17MB |
| Rust  std scoped threads       |      34ms |    1.28x |      17MB |

answer: 277182223

## fib  (median of 5 runs)

| implementation                 |      time |  vs Tern |  peak RAM |
|--------------------------------|-----------:|---------:|----------:|
| Tern  nested parallel:         |     116ms |    1.00x |       2MB |
| Go    goroutine + WaitGroup    |     171ms |    1.47x |      46MB |
| Rust  rayon::join              |     114ms |    0.98x |       2MB |

answer: 701408733

## nbody  (median of 5 runs)

| implementation                 |      time |  vs Tern |  peak RAM |
|--------------------------------|-----------:|---------:|----------:|
| Tern                           |    1083ms |    1.00x |       2MB |
| Go                             |    2719ms |    2.51x |       4MB |
| Rust                           |    1007ms |    0.93x |       1MB |
| Rust  (length hidden)          |    1602ms |    1.48x |       1MB |

answer: -0.16905990680657604

## sieve  (median of 5 runs)

| implementation                 |      time |  vs Tern |  peak RAM |
|--------------------------------|-----------:|---------:|----------:|
| Tern                           |     645ms |    1.00x |      25MB |
| Go                             |     729ms |    1.13x |     196MB |
| Rust                           |     651ms |    1.01x |     192MB |

answer: 11078937

## trees  (median of 5 runs)

| implementation                 |      time |  vs Tern |  peak RAM |
|--------------------------------|-----------:|---------:|----------:|
| Tern                           |     277ms |    1.00x |      66MB |
| Go                             |    1575ms |    5.68x |     164MB |
| Rust                           |     810ms |    2.92x |      75MB |
| Rust  + mimalloc               |     371ms |    1.34x |      96MB |

answer: long lived tree of depth 21 check: 4194303
