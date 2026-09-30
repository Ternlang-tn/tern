# Generics benchmark

A binary min-heap (5M pushes, then 5M pops, of ints) and a merge sort (3M floats), written
three ways:

- `generic.tn`: once, generic over `T: Ord` (`Heap[T]`, `heap_push[T]`, `merge_sort[T]`),
  used with `int` and `float`;
- `handwritten.tn`: the same code written by hand for `int` and for `float`;
- `rust/`: the same algorithm with Rust generics (`T: PartialOrd + Copy`, monomorphized).

```text
tern build bench/generics/generic.tn -o /tmp/generic
tern build bench/generics/handwritten.tn -o /tmp/handwritten
(cd bench/generics/rust && cargo build --release)
/usr/bin/time -l /tmp/generic        # macOS: "instructions retired"
```

All three print the same checksums.

## Results

Apple M-series, macOS, clang -O2 (tern build), Rust release with fat LTO. The machine was
shared with other jobs, so the table leads with what the load disturbs least: instructions
retired, then cycles (both from `/usr/bin/time -l`). Wall time is there for scale only.

| Program | Instructions | Cycles | Wall |
|---|---|---|---|
| Tern, generic | 5.81 G | 3.80 G | 1.06 s |
| Tern, handwritten | 5.81 G | 4.12 G | 1.39 s |
| Rust, generic | 3.88 G | 3.60 G | 0.98 s |
| Tern before field-array hoisting (generic = handwritten) | 8.50 G | 6.2 G | 1.70 s |

- **Generic and handwritten Tern run the same code.** An instance is an ordinary C function
  with the concrete types: the generated C differs only in names and function order, and
  the instruction counts match. The cycle and wall differences are measurement noise.
- **Tern is within 1.06x of Rust in cycles, and needs 1.5x its instructions.** In
  `heap_pop`, `h.items` is an array in a struct field reached through a `mut` parameter.
  Before hoisting, every access decoded the field's compressed array reference and every
  write re-checked that the array was unshared (8.50 G instructions, 2.2x Rust). Now a loop
  that only reads and writes elements of such a field makes the array unique once, before
  the loop, and then works through a plain pointer (compiler/codegen/cgen_uniq.tn,
  `hoistable_fields`). What remains is mostly bounds checks, which Rust keeps too but
  schedules better, and the 64-bit wrapping arithmetic.

### Update 2026-09-29: `mut` array parameters are hoisted too

A loop that only reads and writes elements of a `mut` array parameter now loads the array
into a C variable before the loop (compiler/codegen/cgen.tn `hoist_params`); each access used
to reload it through the parameter's pointer, `(*xs_p)`, a load the C compiler couldn't move
out of the loop past its bounds checks. The merge sort's inner loop now has the same
instructions as Rust's. Best of 7 interleaved runs, load ~15:

| Program | Instructions | Cycles (best) |
|---|---|---|
| Tern, generic, before | 5.67 G | 4.81 G |
| Tern, generic, now | **5.01 G** | **4.47 G** |
| Rust, generic | 3.87 G | 4.78 G |
| merge sort alone: Tern before / now / Rust | 2.26 / **1.63** / 1.63 G | 1.22 / **1.08** / 1.07 G |

The rest of the instruction gap is the heap, whose loads miss the cache often enough that
Tern is already faster there in cycles. Other benchmarks whose C changed (n-body, trees):
instructions and output unchanged.
