# Array builtins benchmark

`sum`, `min`/`max`, `sorted`, and `reversed` on 10M random ints (and the same values as
floats), against Rust's iterators and Go's `slices` package. Each run does one workload
(the argument). The same element changes on every repeat, so no compiler can hoist the work
out of the loop. All three print the same checksums.

```text
tern build bench/arrays/arrays.tn -o /tmp/arrays
(cd bench/arrays/rust && cargo build --release)
(cd bench/arrays/go && go build -o /tmp/arrays_go .)
/usr/bin/time -l /tmp/arrays sumi        # macOS: "instructions retired"
```

| Mode | Work |
|---|---|
| `sumi`, `sumf` | 200 x `sum` of 10M ints / floats |
| `maxi`, `maxf` | 200 x (`max` + `min`) of 10M ints / floats |
| `sorted` | 5 x a sorted copy of 10M ints |
| `reversed` | 20 x a reversed copy of 10M ints |
| `reversed_small` | 200,000 x a reversed copy of 1,000 ints |

## Results

Apple M-series, macOS, 2026-09-29; Rust 1.95 release with fat LTO, Go 1.25. The machine
was shared (load 35-70), so the table shows instructions retired (from `/usr/bin/time -l`),
minus each program's setup (the `none` mode: building the arrays). Lower is better.

| Workload | Tern | Rust | Go |
|---|---|---|---|
| `sum` ints | **2.00 G** | 2.00 G | 10.04 G |
| `sum` floats | **4.02 G** | 4.04 G | 10.09 G |
| `max` + `min` ints | **6.53 G** | 28.05 G | 23.86 G |
| `max` + `min` floats | **4.52 G** | 13.03 G | 19.99 G |
| `sorted` | **3.02 G** | 10.53 G (`sort`; `sort_unstable` 8.48 G) | 18.13 G |
| `reversed`, 10M | **0.31 G** | 0.31 G | 1.31 G |
| `reversed`, 1,000 | **0.30 G** | 0.43 G | 3.00 G |

Peak memory (max RSS) is the same as Rust's (154-156 MB of arrays, 230 MB with a reversed
copy), except `sorted`: Tern 235 MB, Rust 270 MB, Go 484 MB.

- `sum` ties Rust: both are one vectorized loop (floats add in order, as Rust's `sum` does).
- Int `max`/`min` vectorize in Tern; Rust's `iter().max()` doesn't.
- Float `max`/`min` (runtime/arrays.h) use four explicit vector accumulators: a plain `fmax`
  loop becomes a NaN-checking reduction that costs three times the instructions (Rust's
  fold gets the same one). NaNs are skipped, like Rust's `f64::max`.
- `sorted` on ints sorts a copy of the values in place (runtime/fn.h `tern_sort_keys`): one
  in-place radix pass on the top byte, then radix passes inside each bucket, with scratch only
  as large as the largest bucket. Other `sort_by` keys keep the stable key-and-index sort.
- `reversed` on plain values copies straight into place backwards (it vectorizes).
- Big arrays: one freed block over the allocator's 64 MB warm budget now stays warm until the
  program needs other non-resident memory, so a program that makes and drops a 100 MB array
  per step reuses it (before: 108k page faults for `reversed`, now 15k, like Rust). It
  never raises peak memory: bench/tern's ten programs have the same max RSS as before.
