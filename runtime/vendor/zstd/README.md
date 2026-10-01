# zstd (vendored)

Zstandard 1.5.7 (https://github.com/facebook/zstd, BSD license, see LICENSE), for `import compress`.

- `zstd.c` is the release's single-file library (`build/single_file_libs/combine.sh -r ../../lib
  -x legacy/zstd_legacy.h -o zstd.c zstd-in.c`) with two changes to `zstd-in.c` first: no
  `ZSTD_MULTITHREAD` (single-threaded on every target, so it builds for wasm too), and no
  `dictBuilder/` files (training dictionaries isn't exposed).
- `zstd.h` and `zstd_errors.h` are `lib/zstd.h` and `lib/zstd_errors.h`.

The compiler builds `zstd.c` once per target and flag set into the build cache
(`compress_object` in compiler/main.tn) and links that object into programs that import
compress; runtime/compress.h is the Tern side.
