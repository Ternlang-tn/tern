# simd

The `simd` module works on 16 bytes at once. A `bytes16` is a value like an `int` (no
allocation), and each operation is one instruction on ARM (NEON), x86 (SSE2/SSSE3) and
wasm (SIMD128), or a short loop where there's none: for scanning text, parsing, byte tables
and checksums. `std re` finds where a match may start with it.

```tern
import simd

# the first digit in s, 16 bytes a step
fn first_digit(s: str) int:
    zero = simd.splat(48)
    nine = simd.splat(9)
    i = 0
    while i + 16 <= len(s):
        k = simd.first_lane(simd.le(simd.load(s, i) - zero, nine))   # '0'..'9' -> 0..9
        if k < 16:
            return i + k
        i += 16
    while i < len(s):                      # the last few bytes one at a time
        if s.byte(i) >= 48 and s.byte(i) <= 57:
            return i
        i += 1
    return -1

fn main():
    print(first_digit("order number: 4711, shipped"), first_digit("none here"))
    v = simd.load("Hello, bytes16!!", 0)
    print(simd.bits(simd.eq(v, simd.splat(108))))           # lanes holding 'l'
    hex = simd.of("0123456789abcdef")                        # a 16-entry table
    print(simd.to_str(simd.lookup(hex, simd.load("\x00\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0a\x0b\x0c\x0d\x0e\x0f", 0))))
```

```output
14 -1
12
0123456789abcdef
```

## Functions and operators

```text
simd.load(s: str, i: int) bytes16      s[i..i+16] (a runtime error past the end)
simd.of(t: str) bytes16                a 16-byte string as a bytes16 (a table for lookup)
simd.splat(b: int) bytes16             every lane b (0 to 255)
simd.to_str(v: bytes16) str            the 16 bytes as a string
a & b, a | b, a ^ b, ~a                lane by lane
a + b, a - b                           lane by lane, wrapping (250 + 10 is 4)
a << n, a >> n                         every lane shifted by n (0 to 7), zeros shifted in
a == b, a != b                         all 16 lanes equal (a bool)
simd.eq(a, b) bytes16                  255 in the lanes where a == b, else 0
simd.lt(a, b), simd.le(a, b)           ... where a < b / a <= b (as bytes: 0 to 255)
simd.min(a, b), simd.max(a, b)         lane by lane
simd.lookup(t, i) bytes16              lane k is t's lane i[k] (0 if i[k] >= 16)
simd.bits(v) int                       bit k set when lane k isn't 0 (16 bits)
simd.first_lane(v) int                 the first lane that isn't 0 (16 if none)
simd.any(v) bool                       a lane isn't 0
simd.lane(v, k) int                    lane k (0 to 15)
simd.first(m) int                      the lowest set bit of m (64 if none)
```

`simd.lookup` is the building block of byte-classification tricks: split each byte into its
low and high nibble (`v & simd.splat(15)`, `v >> 4`), look each up in a table of 16, and AND
the two; that is how `re` checks three bytes of a few literal strings at 16 positions in a
handful of instructions (Teddy). A `bytes16` can be a struct field or an array element and
compares with `==`; it can't be a map key or go to JSON.
