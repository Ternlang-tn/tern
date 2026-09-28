# Zero-copy string slices

Status: partly done. The two compiler fusions and the ternq span store below are
implemented; a `str` view type is a proposal, and this document argues for waiting.

**The problem, as ternq showed it:** a Tern substring `s[a..b]` is a copy. A broker
that receives a 100-message frame and keeps each body as its own string copies every
byte one extra time and makes one allocation per message. Rust's `Bytes` avoids both:
a slice shares the frame's buffer and bumps a refcount. In the original benchmarks
this cost ternq 16% on batch publish and 56% more memory after recovery.

## What was done instead (no new type)

1. **Append fusions in the compiler** (`core.py` and `selfhost/cgen.tn`,
   `str_appends`):
   - `s += x[a..b]` compiles to `str_append_slice(&s, x, a, b)`, one `memcpy` with no
     temporary string. Bounds work exactly like the slice's (clamped `hi`, and a `lo`
     past the end is an error).
   - `s += f"..."` appends each part to `s` directly instead of building the formatted
     string first.

   Both apply to locals, `mut` parameters, fields and array elements (the existing
   in-place append paths), and only when the target isn't named on the right-hand side.
2. **Spans instead of substrings** (ternq's `Store`): a message is `(the string it
   arrived in, offset << 32 | length)`. The string is refcounted, so keeping it is a
   refcount bump; a batch frame or a recovered 64 MB segment is shared by all of its
   messages, exactly like `Bytes`. Reading a body out is `buf[o..o + n]` (a copy), but
   the hot path never does that: delivery appends it with fusion 1.
3. **Supporting runtime fixes:** `fs.read` leaves one spare byte, so passing a file's
   contents to an `extern` needs no NUL-terminating copy (without this, CRC-checking
   each record of a segment copied the whole 64 MB segment per record). `"".join`
   allocates the exact result once. Big blocks got four size classes per power of two.

Result (see `bench/queue/results.md`): batch publish went from 16% behind Rust to 13%
ahead, recovery memory from 254 MB to Rust's (162 vs 163 MB), and no per-message copy
is left in the broker's publish path.

## Why not a `str` view type (yet)

A real view would change `Str_t` from `{rc, len, data[]}` (the bytes inline) to either
a fat value (pointer, offset, len), or a second block kind that points into a parent.
Either way:

- Every string operation in `runtime/strings.h`, every `extern` string conversion, the
  JSON and HTTP code, and the compressed 32-bit references in structs and arrays (which
  assume one block per string) would need a second path. So would both compilers.
- Views pin their parent. One 20-byte view kept in a map keeps a 64 MB segment alive,
  and nothing in the program says so. Rust users meet this with `Bytes` too, but they
  opted in. In Tern every `s[a..b]` would silently become one.
- Copy-on-write already gives the main win: passing, storing, and returning strings
  never copies. Copies happen only at `s[a..b]`, and fusion 1 removes the most common
  pattern (slice-then-append).

What would justify a view type later: a program whose hot path must *keep* many small
pieces of one big buffer as separate values (a zero-copy parser that returns a
`[str]` of fields, for instance) and where spans are too awkward. If that comes, a
`bytes.View` library type (a buffer plus offset and length, with explicit `.copy()`)
keeps the pinning visible and leaves `str` alone.
