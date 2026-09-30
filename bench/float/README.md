# Float kernels and multiply-add fusion

`tern build` compiles with `-ffp-contract=fast`. This directory is the evidence for that
choice: nine float kernels, each compiled from the same C (`tern emit`) three ways:

- **on**: clang's default. `a * b + c` inside one expression becomes a fused multiply-add
  (one rounding instead of two), decided in the front end, before any optimization.
- **fast**: the same fusion, but decided in the back end, after vectorization, and also
  across statements. It is still exact IEEE arithmetic otherwise: no reassociation, no
  "fast math".
- **off**: never fuse, as Rust does.

```text
bin/tern run bench/float/run.tn            # RUNS=7, CC=clang, or name kernels: -- nbody mandel
```

## Results

Apple M4 Pro, macOS, median cycles of 5 interleaved runs (cycles barely move with the
machine's load; it was 6.5):

| kernel | on | fast | off | fast vs on | off vs on |
|---|---:|---:|---:|---:|---:|
| nbody (bench/tern) | 4.624 G | 3.953 G | 4.305 G | **-15%** | -7% |
| spectral (spectral norm) | 0.514 G | 0.407 G | 0.407 G | **-21%** | -21% |
| stats (mean and variance) | 0.577 G | 0.451 G | 0.451 G | **-22%** | -22% |
| particles (integrate positions) | 0.073 G | 0.062 G | 0.068 G | **-15%** | -7% |
| horner (degree-7 polynomial) | 0.206 G | 0.205 G | 0.320 G | 0% | +55% |
| dot | 0.484 G | 0.483 G | 0.488 G | 0% | +1% |
| matmul (400x400) | 0.168 G | 0.168 G | 0.169 G | 0% | 0% |
| transform (3x3 rotation) | 0.075 G | 0.075 G | 0.076 G | 0% | +1% |
| mandel (Mandelbrot, 1600x1600) | 0.287 G | 0.324 G | 0.360 G | +13% | +26% |

- **Why `on` was slow:** fusing inside each expression first turns `x*x + y*y` into one
  scalar `fmadd` before the SLP vectorizer runs, and then it can no longer pair the same
  work on two bodies into one SIMD instruction. In n-body, `fast` computes two pairs' square
  roots and divides at a time (`fsqrt.2d`, `fdiv.2d`), as Rust does; with `on` all ten are
  scalar. n-body went from 12.0G to 8.87G instructions, ahead of Rust's 10.47G.
- **Why not `off`:** it vectorizes too, but gives up fusion where fusion is the speedup:
  Horner's rule, a chain of `x * acc + c`, is 55% slower without it.
- **The loss:** Mandelbrot is 13% slower with `fast`. Its loop computes `zr*zr` twice
  (in the escape test and in the update); `on` fuses each copy into its own multiply-add,
  while `fast` computes it once and adds separately, which lengthens the chain from one
  iteration to the next. It is still ahead of Rust's rule (`off`, 0.360 G). No kernel
  here that `fast` speeds up has an equivalent loss, so `fast` is the default.
- **Results can differ in the last digits** from `on` (the "outputs" column of run.tn's
  table), as they already do between machines with and without fused multiply-add: a
  fused operation rounds once. n-body's energy agrees to 11 digits.
