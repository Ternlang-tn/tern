# libdeflate (vendored)

libdeflate 1.26 (https://github.com/ebiggers/libdeflate, MIT license, see COPYING), for
`import compress`: gzip, zlib and raw deflate, whole buffers at a time.

- `lib/`, `libdeflate.h` and `common_defs.h` are the release's, unchanged.
- `libdeflate.c` includes every `lib/*.c` (and the arm / x86 CPU-feature files) so it builds
  as one object; `BITBUF_NBITS` is undefined between the compressor and decompressor, which
  define it differently.

The compiler builds `libdeflate.c` once per target and flag set into the build cache
(`vendor_object` in compiler/main.tn), like zstd, and links it into programs that import
compress; runtime/compress.h is the Tern side.
