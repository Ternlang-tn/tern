# Standard-library benchmarks

`tern run bench/std/run.tn -- [crypto csv fileio regex strings tlsclient pg pgrows redis]`: Tern vs Go vs Rust, Apple M-series (14 cores),
macOS, 2026-09-28. Machine load average 10-14 from other builds during every run, so
numbers are the best of interleaved runs; relative order was stable across runs.

## crypto (one thread)

| | Tern | Go | Rust |
|---|---|---|---|
| SHA-256, 64 MiB | 1937 MB/s | 2042 MB/s | 1930 MB/s (`sha2` + asm) |
| HMAC-SHA256 of 64 bytes | 140 ns | 416 ns | 140 ns |
| Argon2id m=19 MiB t=2 p=1 | 20.7 ms | 40.5 ms | 21.6 ms |
| PBKDF2-SHA256, 600k iterations | 38.1 ms | 68.2 ms | 47.2 ms |
| ChaCha20-Poly1305, 1 MiB messages | 678 MB/s | 1238 MB/s | 713 MB/s (`chacha20poly1305`) |

Go wins SHA-256 bulk throughput by ~5% and ChaCha20-Poly1305 by ~1.8x (its arm64 assembly;
Tern's is portable C, 5% behind Rust's); the rest is a tie with Rust or a Tern win.

**Update 2026-09-29: ChaCha20-Poly1305 is now the fastest of the three.** ChaCha20 runs 8 blocks
at a time in portable vector C (`vector_size` types: NEON, SSE2 or wasm SIMD, with a scalar
path left for the tail), and Poly1305 uses 44-bit limbs with 128-bit products on 64-bit
targets (26-bit limbs stay on wasm32, where 128-bit multiplies are calls). Best of 5
interleaved runs, load ~25: **Tern 1236-1340 MB/s**, Go 1233 MB/s (arm64 assembly), Rust
641 MB/s; Tern before: 638 MB/s. Same checksum in all. Checked against the previous code on
RFC 8439's vector and 20,001 random key/nonce/AAD/length cases (0-1 MiB, and the block
counter wrapping) on arm64, x86_64 and wasm with and without SIMD: identical output.
x86_64 (Rosetta) sealing went 359 -> 989 MB/s; wasm with SIMD 493 -> 769 MB/s.

**Update 2026-10-02: SHA-256 and SHA-512.** SHA-256's rounds were one register move slower
per four rounds than Go's assembly (clang put the copy of the state on the critical chain);
they are now three instructions of asm in Go's order. SHA-512 uses the ARMv8.2 `sha512h`
instructions (it was portable C), and Linux arm64 builds, which target generic armv8.2-a,
now ask the CPU at run time instead of falling back to portable C (in Docker on the same
machine: SHA-256 255 -> 2540 MB/s, SHA-512 500 -> 1620 MB/s). Best of 5 interleaved runs,
load average 6 at the start:

| | Tern | Go | Rust |
|---|---|---|---|
| SHA-256, 64 MiB | **2824 MB/s** (was ~15% behind Go) | 2775 MB/s | 2492 MB/s |
| SHA-512, 64 MiB | 1659 MB/s (was 650) | 1586 MB/s | 1675 MB/s |
| HMAC-SHA256 of 64 bytes | **101 ns** | 244 ns | 110 ns |
| Argon2id m=19 MiB t=2 p=1 | **10.4 ms** | 18.4 ms | 11.0 ms |
| PBKDF2-SHA256, 600k iterations | **25.4 ms** | 57.1 ms | 40.4 ms |
| ChaCha20-Poly1305, 1 MiB messages | **1326 MB/s** | 1214 MB/s | 709 MB/s |

SHA-512 is a tie with Rust's `sha2` (which uses the same instructions). Also 2026-10-02:
`crypto.unhex` and base64 decoding take 16 characters at a time in portable vector code
(36 MB: unhex ~900 -> ~5000 MB/s vs Go 1800; base64 decode ~2200 -> ~2900 vs Go ~3100, where
the page faults of the fresh output now dominate).

## fileio (one thread)

`fs.File` a piece at a time on a 73 MB file of 2M lines (in the page cache): `put` per line,
`read_line` to the end, `read_some` in 64 KB and 100-byte pieces; Go uses `bufio`, Rust
`BufReader`/`BufWriter`. Best of 7 interleaved runs, 2026-09-29, load average 25-49 (absolute
numbers are low; the order held in every run).

| | Tern | Go | Rust | Tern before |
|---|---|---|---|---|
| put | **788 MB/s** | 257 MB/s | 545 MB/s | 453 MB/s |
| read_line | **2779 MB/s** | 1303 MB/s | 1929 MB/s | 739 MB/s |
| read_some 64 KB | 15161 MB/s | 15102 MB/s | 15401 MB/s | 16670 MB/s |
| read_some 100 B | 7693 MB/s | 4821 MB/s | 7688 MB/s | 2417 MB/s |

"Before" is stdio (measured at load ~5, so it flatters the old code): `fread` per call, and a
`fgets` loop per line. Files now have their own 64 KB buffer over read(2)/write(2) with a
spinlock per file (stdio's lock took ~40% of a `put`); `read_line` is a `memchr` in the buffer
and one allocation. 64 KB reads are one read(2) straight into the string: the same cycles as
a C read loop (the syscall copy is all of it). A 100-byte `read_some` allocates its string,
which Rust's reused buffer doesn't, and still ties it.

## regex (one thread)

`re` against Go's `regexp` and Rust's `regex` crate 1.x (`(?-u)` for ASCII `\w \d \b`, like
Go and Tern), on the same 8.3 MB of generated log-like text (a million words, some emails,
dates and numbers); MB/s of text scanned, best of 5 interleaved runs, load average ~7. Each
program prints a count or checksum after every number, and the three agree.

| | Tern | Go | Rust |
|---|---|---|---|
| literal `Sherlock` (count) | **10745 MB/s** | 890 MB/s | 8946 MB/s |
| `\b\d+\b` (count) | **1787 MB/s** | 65 MB/s | 1062 MB/s |
| `\s+` replace_all | 203 MB/s | 52 MB/s | **221 MB/s** |
| `(?i)error\|warning\|fatal` (count) | 637 MB/s | 26 MB/s | **894 MB/s** |
| email `[\w.+-]+@[\w-]+\.[\w.]+` (count) | 606 MB/s | 45 MB/s | **1257 MB/s** |
| `(\d{4})-(\d{2})-(\d{2})` with groups | 904 MB/s | 59 MB/s | **1824 MB/s** |
| peak RSS (whole program) | 60 MB | 54 MB | 29 MB |

Tern is 12-40x faster than Go (a Pike VM only) everywhere, and beats Rust on a plain literal
(memchr on the rarest byte) and on `\b\d+\b` (a 16-byte vector prefilter for the first
byte, then the DFA). Rust is 1.1-2x faster on the rest: its case-insensitive alternation
uses Teddy (SIMD multi-literal search), and its group extraction uses a one-pass DFA where
Tern runs a forward DFA, a reverse DFA and a bounded backtracker per match. Those are the
next things to add. The Tern engine is checked against Go's `regexp` (RE2 semantics) on
~40,000 random patterns and texts, valid and broken UTF-8: every match, group span, full
match, find_all, count and replacement agrees.

### Update 2026-09-29: Teddy prefilter and one-pass captures

`runtime/re.h` gained a Teddy-style prefilter (up to 16 literal alternatives, including
`(?i)` ones through a per-byte 0x20 mask, found 16 bytes at a time with nibble-table
shuffles: NEON, SSSE3, wasm SIMD, or a scalar table) and one-pass / fixed-offset capture
extraction. Best of 6 interleaved runs of `tern/regex.tn`, load average ~30 (MB/s; every
program printed the same counts):

| | Tern before | Tern now | Rust |
|---|---|---|---|
| literal `Sherlock` | 9249 | 8701 | 7406 |
| email | 1610 | 1635 | 985 |
| `(?i)error\|warning\|fatal` | 502 | **1697** | 663 |
| `\b\d+\b` | 1220 | 1376 | 691 |
| `(\d{4})-(\d{2})-(\d{2})` with groups | 1017 | **1515** | 1244 |
| `\s+` replace_all | 102 | 126 | 110 |

Tern now leads every row. The literal row's dip is load noise: a literal-only build runs
3.8% fewer instructions than before at the same cycle count. Checked against the previous
engine on ~328,000 random pattern/text cases (arm64, x86_64, wasm with and without SIMD):
0 differences.

### Update 2026-10-02: matches one at a time, and memory below Rust's

`for m in r.find_all(s):` no longer builds the array of every match first: the code
generator turns it into a loop over `tern_re_next` (re_all resumed from where the last match
ended, the same rules for empty matches) and one `re.Match` at a time, like Rust's
`captures_iter`. `replace_all` sizes its result to the text at the first match (as Rust's
regex does) instead of doubling into a block up to twice the size, and returns the text
itself when nothing matches. Best of 5, load average ~5, MB/s:

| | Tern | Go | Rust |
|---|---|---|---|
| literal `Sherlock` | **11,378** | 872 | 8,895 |
| email | **1,957** | 45 | 1,249 |
| `(?i)error\|warning\|fatal` | **2,157** | 26 | 919 |
| `\b\d+\b` | **1,744** | 65 | 1,092 |
| `(\d{4})-(\d{2})-(\d{2})` with groups | **2,451** (was ~2,300) | 59 | 1,804 |
| `\s+` replace_all | **259** | 53 | 227 |
| peak RSS (whole program) | **27 MB** (was 48) | 54 MB | 30 MB |

The cost, measured and accepted: in this program (all six phases in one `main`) the whole
run takes ~2% more cycles than before, with the count and replace rows 2-5% lower in
interleaved medians, though each phase built and run alone measures the same as before
(instructions equal) and the captures phase 5-8% faster. Checked: the lazy loop against
the array on 20,000 random pattern/text cases (empty matches, `break`/`continue`/`return`
in the body, another regex used inside it, matches kept, the text reassigned in the loop)
on arm64, x86_64 and wasm; no leaks (`TERN_STATS`).

### Update 2026-10-04: the engine is written in Tern

`runtime/re.h` (2,231 lines of C) is gone: the parser, the compilers to character and byte
programs, the Pike VM, the bounded backtracker, the one-pass walk, the lazy DFA and the
prefilters are Tern in `library/std/re/`. What it took from the language and the compiler,
all general: read-only struct parameters over 32 bytes passed by pointer (a call copied
re's 400-byte program each time), `s[a..b] == t` compared in place, a `bytes16` SIMD type
(`std simd`: the 16-byte first-byte scan and Teddy), lazily computed `const`s (the pattern
cache), `task.shared` without the task runtime (re's DFA cache, on wasm too), `s.reserve(n)`,
and split builds that keep a module's functions in one unit (a program importing `re` is
over the 200 KB split threshold; scattered units cost it 20%). Best of 5, MB/s:

| | Tern (C engine before) | Tern now | Go | Rust |
|---|---|---|---|---|
| literal `Sherlock` | 11,378 | 8,630 | 881 | 8,945 |
| email | 1,957 | **1,297** | 45 | 1,257 |
| `(?i)error\|warning\|fatal` | 2,157 | **1,848** | 26 | 902 |
| `\b\d+\b` | 1,744 | **1,196** | 66 | 1,096 |
| `(\d{4})-(\d{2})-(\d{2})` with groups | 2,451 | **2,172** | 59 | 1,966 |
| `\s+` replace_all | 259 | 211 | 53 | **226** |
| peak RSS (whole program) | 27 MB | **26.7 MB** | 54 MB | 30 MB |

The Tern engine beats Rust on email, the case-insensitive alternation, digits and captures,
and is 4-7% behind on the plain literal and on replace; it is 10-70x faster than Go. It is
not yet the C engine's equal: it runs ~1.5x the instructions per match on short matches
(email, digits). About half of that is bounds checks in the DFA's loops (the transition
table and the byte classes), the rest per-match call overhead. Checked against the C engine
before it was removed: ~180,000 random pattern/text cases (matches, groups, full, test,
count, find_all, replace), 0 differences.

### Update 2026-10-04 (later): ahead of Rust on every row

Four changes to the Tern engine: DFA rows padded to a power of two (a state from its row is a
shift, not a division), `_start`'s common path small enough to inline, a literal counted in
one SIMD loop (64 places a step, no search per match), and the 16-byte first-byte scan used
for first bytes up to ~25% of text (whitespace: `\s+` stops stepping the DFA through every
other byte). Best of 5, MB/s:

| | Tern | Go | Rust |
|---|---|---|---|
| literal `Sherlock` | **11,194** | 889 | 8,928 |
| email | **1,655** | 45 | 1,264 |
| `(?i)error\|warning\|fatal` | **1,854** | 26 | 904 |
| `\b\d+\b` | **1,359** | 66 | 1,095 |
| `(\d{4})-(\d{2})-(\d{2})` with groups | **2,429** | 59 | 1,961 |
| `\s+` replace_all | **350** | 53 | 226 |
| peak RSS (whole program) | **26.7 MB** | 54 MB | 30 MB |

Checked against golden files written by the previous engine (itself checked against the C
engine): ~11 MB of results over random patterns and texts, identical.

## strings: split (one thread)

`s.split(sep)` on three ~36-40 MB texts: `uniform` (one 72-byte line 500,000 times, split on
`"\n"`), `lines` (random lengths 0-140) and `words` (random lengths 1-12, split on `" "`).
`*_array` builds and drops the whole array of pieces (Go `strings.Split`, Rust
`collect::<Vec<&str>>()`); `*_loop` is `for w in s.split(sep)` (Go `strings.SplitSeq`, Rust
`str::split`). Go's and Rust's pieces are views into the text; Tern's are strings of their
own. MB/s, best of 5 interleaved runs, 2026-10-02, load average ~5; the three print the same
checksums.

| | Tern | Go | Rust | Tern on 2026-10-01 |
|---|---|---|---|---|
| uniform lines, array | **9,116** | 7,900 | 8,296 | ~7,000 |
| uniform lines, loop | **18,598** | 8,049 | 9,288 | ~9,500 |
| random lines, array | **6,796** | 4,855 | 3,500 | ~3,400 |
| random lines, loop | **6,400** | 4,788 | 3,689 | ~4,400 |
| random words, array | **990** | 776 | 611 | ~880 |
| random words, loop | **1,457** | 724 | 656 | ~800 |

Rust's loop reaches ~15,000 MB/s on the uniform lines in a program that does only that
(here it shares the binary with the array runs); Tern still leads it. What changed
(runtime/strings.h, compiler/codegen/cgen.tn `split_foreach`):

- The separator count that sizes the array was compiled to 32-bit lanes (16 instructions
  per 16 bytes); `tern_count_byte` counts in 8-bit lanes (2).
- The loop takes a literal separator's byte as a constant, and keeps a bit per byte for two
  64-byte chunks: each piece is a count-trailing-zeros, and the next chunk's compares are
  done a chunk early, so running out of bits is a branch on a register, not on a load.
- The array split works in two passes on strings of 64 bytes or more: the separators'
  offsets go into the array's own slots (two written per 64 bytes whether or not there are
  two, the rest in a loop), then each offset becomes its piece, copied as eight 16-byte
  moves at clamped offsets with no branch on the length. Pieces of random length no longer
  mispredict a branch each. Fixed-width records (the first 8 pieces one length) keep the
  one-pass loop, whose branches repeat with them.

**Linux** (Docker Desktop's arm64 VM on the same machine, 4 CPUs, glibc; Tern built from
`bootstrap/` in the container; best of 3, MB/s):

| | Tern | Tern before (fa4813c) | Go | Rust |
|---|---|---|---|---|
| uniform lines, array | 7,689 | 6,111 | 6,983 | **7,966** |
| uniform lines, loop | **16,878** | 10,569 | 7,204 | 8,296 |
| random lines, array | **5,855** | 3,558 | 4,569 | 3,431 |
| random lines, loop | **7,806** | 5,337 | 4,538 | 3,491 |
| random words, array | **927** | 876 | 703 | 541 |
| random words, loop | **1,469** | 939 | 674 | 659 |

Rust keeps one row in the VM: uniform lines into an array, by ~3% (each alone: Tern ~8,600,
Rust ~8,900). A profile there puts 22% in freeing the dropped array (one refcount check and
free-list push per piece; Rust frees one buffer of views). Neither `ldapr` instead of `ldar`
(+rcpc) nor a hand-written release loop changed it. x86_64 was checked for the same pieces
only: this machine runs x86_64 Linux under emulation, so its speed there isn't measured.

**WebAssembly** (wasmtime 49 on the same machine; Tern `--target wasm`, Rust
`wasm32-wasip1` with `+simd128`, Go `GOOS=wasip1`; MB/s). The runtime's 16-byte vector
paths (split, counting a byte, short-needle search) were NEON/SSE2 only, so wasm split
arrays a byte at a time; they now have a wasm SIMD128 version too, and without SIMD
(`TERN_WASM_SIMD=0`) the array split searches 8 bytes at a time.

| | Tern | Tern before | Go | Rust |
|---|---|---|---|---|
| uniform lines, array | **7,529** | 943 | 865 | 5,236 |
| uniform lines, loop | **12,368** | 10,343 | 4,365 | 5,302 |
| random lines, array | **6,403** | 826 | 793 | 2,927 |
| random lines, loop | **5,513** | 4,382 | 3,005 | 2,990 |
| random words, array | **909** | 488 | 253 | 506 |
| random words, loop | **1,332** | 883 | 486 | 477 |

The same change gives wasm the paired-byte substring search native already had
(`s.find`, `contains`, `replace`): an 11 MB text, 5-9 byte needles, 2.4-2.9 -> 29-52 GB/s
(wasi-libc's memmem before). Without SIMD the array rows are 2.5-3x what they were (uniform
826 -> 2,668). Checked: split and find/contains/replace against naive versions on wasm with
and without SIMD and natively; the wasm test suite with and without SIMD.

Checked against a naive split on ~290,000 random strings (short and dense, long and sparse,
fixed-width then random) on arm64, x86_64 (SSE2) and wasm. `bench/guard.tn`: words -12%,
lines -9% instructions, nothing slower; bench/tern words and lines tie or improve in cycles.

## csv (one thread)

2026-10-02, best of 7 interleaved runs, load average ~9-13. 40 MB of 8-field rows (ints,
floats, words); `quoted` makes a quarter of the word fields hold a comma, `""` or a line
break. Same checksums in all three. Go is `encoding/csv` (`ReuseRecord` for stream), Rust
the `csv` crate 1.x (`StringRecord` for stream, `Vec<Vec<String>>` for all).

| | Tern | Go | Rust |
|---|---|---|---|
| plain, write | **935 MB/s** | 572 MB/s | 867 MB/s |
| plain, one record at a time | 886 MB/s | 555 MB/s | **1036 MB/s** |
| plain, every row (`parse`) | **815 MB/s** | 415 MB/s | 213 MB/s |
| quoted, write | 819 MB/s | 506 MB/s | 825 MB/s |
| quoted, one record at a time | 620 MB/s | 503 MB/s | **940 MB/s** |
| quoted, every row (`parse`) | **566 MB/s** | 384 MB/s | 217 MB/s |

Tern wins against Go everywhere and builds whole tables 2.6-3.8x faster than Rust. Rust
led record-at-a-time reading (1.17x plain, 1.5x quoted): its `StringRecord` is one buffer
plus field offsets, reused for every record, while each Tern field was its own allocation.

**Update 2026-10-02: Tern leads every row.** Three changes. `row = s[a..b].split(sep)` into a
`[str]` nothing else holds now fills that array's own strings (`str_split_into`, from
cgen.tn's assign_in; `xs[i] = s[a..b]` likewise, `str_set_slice`), so reading record after
record into one row allocates only when a field outgrows its string; a loop splitting lines
into one array runs 25% fewer instructions. Then `csv.next` reads a record with the usual
options in one runtime call (`tern_csv_record`): a 64-byte vector mask of separators, quotes
and line breaks (`tern_mask64_3`; SWAR on targets without vectors), fields straight into
the row's strings, and anything unusual (a misplaced quote) back to the Tern code, which
reports it or reads it lazily. Checked against Go's `encoding/csv` on 200,000 random and
6,000 valid multi-KB inputs (arm64, x86_64, wasm with and without SIMD): the same rows, and
an error exactly where Go has one. Best of 7 interleaved runs, load ~9-17:

| | Tern | Go | Rust |
|---|---|---|---|
| plain, write | **1007 MB/s** | 572 MB/s | 859 MB/s |
| plain, one record at a time | **1415 MB/s** (was 886) | 550 MB/s | 1037 MB/s |
| plain, every row (`parse`) | **928 MB/s** (was 815) | 421 MB/s | 211 MB/s |
| quoted, write | **856 MB/s** | 502 MB/s | 838 MB/s |
| quoted, one record at a time | **1073 MB/s** (was 620) | 499 MB/s | 949 MB/s |
| quoted, every row (`parse`) | **739 MB/s** (was 566) | 390 MB/s | 218 MB/s |

Instructions per pass of record-at-a-time reading (load-independent): plain 0.59G (Rust
0.79G), quoted 0.69G (Rust 0.82G).

## TLS server on Linux (Docker, 4 CPUs; aws-lc bundled)

Method: `bench/std/linux_tls.sh` in one container (`--cpuset-cpus=0-3`, Debian bookworm, arm64
Linux VM on the M-series host). The server gets 1 thread pinned to CPU 0, and the Go load
generator (bench/std/go/tlsload.go) runs on CPUs 1-3. The servers:

- Tern + aws-lc: the default, aws-lc 1.61.4 built by `tern`, linked statically.
- Tern + OpenSSL 3.0: `TERN_TLS=system`, Debian's libssl3, dynamic.
- Rust: axum 0.8 + rustls 0.23 on aws-lc-rs, tokio current_thread.
- Go: `net/http`, GOMAXPROCS=1.

Same ECDSA P-256 certificate, TLS 1.3, X25519MLKEM768. Closed loop: 50 keep-alive connections,
or 50 workers opening a new connection per request (full handshakes), 10 s each, 3
interleaved rounds (medians). Open loop at equal load: 100,000 keep-alive req/s or 4,000
handshakes/s, latency counted from when each request was due. These are medians of 4-5 runs
from two orderings, leaving out the first server started in each container, which ran slow
whichever server it was. Server CPU is the server's user+sys time per request. Host load
average 5.8-7.3 during the runs (other sessions' containers were up), 2026-09-28 11:21-11:36.

| | Tern + aws-lc | Tern + OpenSSL 3.0 | Rust (axum + rustls) | Go |
|---|---|---|---|---|
| keep-alive req/s (closed loop) | **272,576** | 243,566 | 239,753 | 158,784 |
| server CPU per keep-alive request | **3.2 us** | 3.7 us | 3.7 us | 5.8 us |
| full handshakes/s (closed loop) | **8,115** | 6,773 | 7,232 | 5,968 |
| server CPU per handshake | **80 us** | 146 us | 89 us | 165 us |
| p99 at 100,000 keep-alive req/s | **3.3 ms** | 6.1 ms | 5.7 ms | 21.0 ms |
| p99 at 4,000 handshakes/s | **3.9 ms** | 18.7 ms | 4.9 ms | 13.1 ms |
| CPU per request at 100,000 req/s | **4.3 us** | 4.8 us | 4.8 us | 6.7 us |
| CPU per handshake at 4,000/s | **83 us** | 169 us | 94 us | 180 us |
| binary | 2.6 MB | 0.22 MB + libssl | 4.1 MB | 8.0 MB |
| dynamic libraries | libc, libm, libgcc_s | + libssl3, libcrypto3, libsqlite3 | libc, libgcc_s | none (static) |

Tern with aws-lc leads every row. aws-lc brings the assembly X25519, ML-KEM, and P-256 that
OpenSSL 3.0 lacks on arm64, which halves the handshake cost. The keep-alive lead needed one
fix: aws-lc ignores OpenSSL's read-ahead, reading each record's 5-byte header and then its
body. `perf` showed three read(2) calls per request (header, body, EAGAIN) against rustls'
one. Tern's socket BIO now reads whatever has arrived, up to 32 KB, in one call into a
per-thread buffer, and keeps only the leftover per connection (runtime/tls.h). That brings
it to one read and one write per request. Variance is real: single 10-s rounds ranged
±15% (Tern keep-alive 272K-318K, Rust 237K-263K). The order held in every round that
wasn't the container's first.

The macOS table below predates the bundled aws-lc: it's Tern with OpenSSL 3.6. A quick macOS
run with aws-lc gave 7,891 handshakes/s at 84 us per handshake (Rust 6,853 at 92 us).

## TLS server on macOS with OpenSSL 3.6 (one server thread; load from a Go client on the other cores)

Method: servers answer "hello" on `/` with the same ECDSA P-256 certificate over TLS 1.3, one
thread each: Tern `roost.serve_tls` (TERN_ASYNC_THREADS=1, OpenSSL 3.6 linked statically), Go
`net/http` ListenAndServeTLS (GOMAXPROCS=1), Rust axum 0.8 + axum-server with rustls 0.23
(aws-lc-rs provider, tokio current_thread). All three negotiate X25519MLKEM768 (hybrid
post-quantum key exchange). Load: bench/std/go/tlsload.go, keep-alive with 64 connections, and
full handshakes (a new connection per request, no resumption) with 32 workers, 5 s each, 3
interleaved rounds; load average 11.6-13.7 during the runs. Server CPU is the server process's
user+sys time per request.

| | Tern | Go | Rust (axum + rustls) |
|---|---|---|---|
| keep-alive req/s (best / median) | 138,930 / 136,455 | 101,660 / 101,592 | 131,030 / 130,704 |
| keep-alive p99 | 1.29 ms | 1.53 ms | 1.31 ms |
| keep-alive server CPU per request | 6.9 us | 9.6 us | 7.3 us |
| full handshakes/s (best / median) | 5,708 / 5,691 | 6,117 / 6,060 | 7,476 / 7,408 |
| handshake p99 | 9.53 ms | 9.07 ms | 9.79 ms |
| server CPU per handshake | 171 us | 159 us | 92 us |

Rust wins handshakes clearly: aws-lc has assembly X25519 and ML-KEM on arm64, while the
profile of Tern's server shows OpenSSL's C code in those two steps (`fe51_mul` for X25519,
`scalar_ntt` / `matrix_expand` for ML-KEM). OpenSSL 3.6.4 (the version linked) has arm64
assembly for Keccak but not for ML-KEM's arithmetic or X25519. The rustls server also isn't saturated (68% CPU): the load generator is its
limit there. Closing the gap would take a TLS library with assembly for both on arm64
(aws-lc or BoringSSL, which OpenSSL-compatible code can mostly link against), or restricting
the groups to X25519 alone (giving up post-quantum protection, not done). On keep-alive
traffic Tern leads, after routing its sockets through a small custom OpenSSL BIO with
read-ahead that knows when the socket is drained (one read(2) per request instead of about
three).

## TLS client (one client thread; a Go HTTPS server on the same machine, TLS 1.3, ECDSA P-256)

3 rounds, load 11-12:

| req/s (best of 3) | Tern (OpenSSL 3) | Go net/http | Rust reqwest + rustls |
|---|---|---|---|
| new connection per request | 2,585 | 1,570 | 2,574 |
| keep-alive, sequential | 40,376 | 29,818 | 22,192 |
| 50 concurrent keep-alive clients | 120,391 | 81,740 | 77,998 |

Tern and rustls resume sessions on new connections; Go's client doesn't by default.
Executable size of a minimal https GET: Tern 4.78 MB (4.20 stripped; 240 KB with
TERN_OPENSSL_DYNAMIC=1), Go 5.36 MB stripped, Rust 1.52 MB (opt-level=z, LTO, stripped).

## PostgreSQL client (16 connections, 256 tasks, one client thread; PostgreSQL 17 on the same machine)

Method: bench/std/{tern,go}/pg.* and rust/src/bin/pg{,_tp}.rs against the `world` table
(pg_setup.sql). Every client runs 256 tasks / goroutines / tokio tasks on one thread
(TERN_ASYNC_THREADS=1, GOMAXPROCS=1, tokio current_thread with spawned tasks) over a pool of
16 connections with prepared statements. 3 interleaved rounds; load average 14.2 at the
start and 13.1 at the end (other workstreams' builds). Client CPU is user+sys of the client
process per SQL statement (best round).

| req/s (best / median of 3) | Tern pg | Rust tokio-postgres + deadpool | Go pgx (pgxpool) | Rust sqlx (PgPool) |
|---|---|---|---|---|
| single query | 165,732 / 163,719 | 153,343 / 150,400 | 131,983 / 126,430 | 50,958 / 50,193 |
| 20 queries | 8,132 / 8,124 | 7,527 / 7,511 | 6,402 / 6,383 | 2,518 / 2,507 |
| 20 queries + 20 updates | 3,424 / 3,377 | 3,069 / 2,910 | 2,917 / 2,891 | 1,234 / 1,215 |
| client CPU per statement | 6.2 us | 6.7 us | 7.9 us | 19.8 us |

PostgreSQL itself is close to the limit in the 20-query rows (~160K statements/s, the same
rate as single queries), so there the client comparison is mostly the CPU-per-statement row;
sqlx is bound by its one client thread.

### The client in Tern (2026-09-28)

The client above was C in the runtime (runtime/pg.h). It is now Tern: library/pg/wire.tn
speaks the protocol over `net`, and the pool (pg.tn) does its bookkeeping in Tern with
`shared` state. To make that fast, the language got `net.refill` (a read buffer that drops
what was consumed and reads onto its end, with no copy), `task.id()`, a single-allocation
`a + b + c + ...` string concat, and appends that may alias their source. Same benchmark,
one run each, load average 12.6 (so throughput is noisy; instructions are not):

| | Tern pg (Tern) | Tern pg (C, before) | Rust tokio-postgres | Go pgx | Rust sqlx |
|---|---|---|---|---|---|
| single / 20 queries / 20+20 req/s | 139,823 / 7,181 / 3,444 | | 132,598 / 7,810 / 3,121 | 114,614 / 5,736 / 2,776 | 51,515 / 2,589 / 1,238 |
| instructions retired (whole run) | 8.05 G | 7.2-7.4 G | 8.55 G | 11.36 G | 23.57 G |
| peak memory | 5.8 MB | | 3.7 MB | 13.6 MB | 3.9 MB |
| rows100: instructions | 1.25 G | 1.31 G | 2.88 G | 6.60 G | |
| rows100: peak memory | 5.8 MB | 4.8 MB | 3.4 MB | 15.3 MB | |

Loss: single statements take about 10% more instructions than the C client did (still
fewer than tokio-postgres). Most of the difference is task switching (a parked task's stack
is copied aside) and the pool's locked counters on the path where a task waits for a
connection (2%). Rows got cheaper, because DataRow messages now reach the decoder as whole
blocks. Peak memory is 1 MB higher: each connection keeps a 64 KB read buffer.

## PostgreSQL rows into structs (pages of 100 rows; 16 connections, 256 tasks, one client thread)

Method: bench/std/{tern,go}/pgrows.* and rust/src/bin/pgrows{,_sqlx}.rs against the `people`
table (pg_setup.sql: bigint, text, nullable text, nullable float8, bool). Each request reads
100 rows into structs whose nullable columns are Option / pointer fields and sums them. The
Tern side calls a function sqlgen generated (tern/people_db.tn from tern/people.sql), which
uses `pg.fetch`: the compiler writes a decoder for the row struct, so the server's text
fields go straight into the fields. Go: pgx `rows.Scan` into pointer fields (what sqlc
emits). Rust: tokio-postgres + deadpool (`row.get`, binary format), and sqlx `query_as` with
`FromRow`. Best of 5 interleaved rounds; load average 7.7 at the start.
Instructions and peak memory are for the whole client process (one round, 11,264 requests).

| | Tern pg + sqlgen | Rust tokio-postgres | Go pgx | Rust sqlx |
|---|---|---|---|---|
| requests/s (100 rows each) | 101,180 | 61,697 | 29,839 | 20,892 |
| instructions retired | 1.33 G | 2.87 G | 6.56 G | 6.46 G |
| peak memory | 4.8 MB | 8.5 MB | 25.1 MB | 8.8 MB |

Before the generated decoder, `pg.fetch` went through JSON (the server's rows written as
JSON text, then parsed into the structs): 37,839 requests/s and 5.66 G instructions, behind
tokio-postgres. With the decoder but text results: 89,868 requests/s and 1.50 G
instructions; the table's row asks for numbers and booleans in binary once a statement is
prepared, so the server doesn't format them and the client doesn't parse them (+13%).
Measuring memory here also found an allocator bug: an array that grew past
512 bytes by extending in place never gave its smaller block back, so a program building
such arrays over and over (a server's per-request results) took new memory every time
(peak 85 MB for this run, 305 MB for one four times longer). runtime/arrays.h now reuses a
freed block of the size it grows into; peak memory no longer depends on how long it runs.

## Redis client (one client thread, 256 tasks; Redis 8 on the same machine)

Method: bench/std/tern/redis.tn, rust/src/bin/redis.rs (redis-rs 0.27, 16 MultiplexedConnections,
tokio current_thread with spawned tasks), go/redis_rueidis.go (rueidis, auto-pipelining),
go/redis.go (go-redis v9, pool of 16), GOMAXPROCS=1 / TERN_ASYNC_THREADS=1. setget: SET then GET
of a random key per request; pipeline10: batches of 10 INCRs through each client's explicit
pipeline API. 3 interleaved rounds; load average 8.5 at the start and at the end. Client CPU
is user+sys per operation over the whole run (best round).

| ops/s (best / median of 3) | Tern redis | Rust redis-rs | Go rueidis | Go go-redis |
|---|---|---|---|---|
| SET + GET | 900,433 / 890,600 | 1,031,844 / 955,780 | 533,633 / 493,913 | 89,866 / 89,131 |
| batches of 10 INCRs | 3,207,679 / 3,170,162 | 2,990,796 / 2,979,265 | 2,638,594 / 2,527,540 | 715,291 / 673,699 |
| client CPU per operation | 473 ns | 384 ns | 831 ns | 3,234 ns |

**Update (2026-09-28 16:20, after a change to the pool):** a task now keeps to one of the pool's
connections (picked by its task id) instead of a random one per call, as the redis-rs
benchmark does (`conns[i % 16]`). The tasks that one batch of replies wakes then send their
next commands on the same connection, in one write. Before, they scattered over all 16
connections, and each write carried about 4 calls. System calls for the whole run went from
64.8k writes + 24.7k reads to 18k + 17k (redis-rs: 16.7k writev + 17.6k recv). Interleaved
runs, load about 7, client CPU for the run's 727k operations: Tern 0.26-0.28 s (360-385 ns
per operation), redis-rs 0.27-0.28 s (370-385 ns): a tie, from 20% behind. Best of 5 in a
run at load 34 (another job was running): SET + GET 1,080,254 (redis-rs 1,113,992; the Redis
server's one thread is the limit near 1.1M), batches of 10 INCRs 3,517,034 (redis-rs
3,118,708, rueidis 3,146,783).

Tern's connections pipeline automatically with no helper tasks (runtime/net.h): each call
parks once and is woken once, and the flusher yields once per batch. The single Redis
server thread is close to its limit at ~1M SET/GET per second, so there the CPU row is the
client comparison. go-redis doesn't pipeline across goroutines, so on one thread its 256
goroutines wait on 16 connections' round trips.

## path (2026-10-02)

`tern run bench/std/run.tn -- path`: 1M paths from one LCG (a quarter with `./`, `../` or `//`), ns per
path; glob over a 20,000-file tree (1,050 directories). Go: `path`, `path/filepath.Rel`,
`doublestar.FilepathGlob`. Rust: `std::path`, `path-clean`, `pathdiff`, `glob` (patterns compiled
once). Best of 3 interleaved runs, load ~8; checksums equal to Go's (Rust's `parent`/`extension`
and `pathdiff` differ slightly in what they return, so theirs differ).

| | Tern | Go | Rust |
|---|---|---|---|
| clean | **37 ns** | 74 ns | 199 ns |
| dir+base+ext+stem | **45 ns** | 61 ns | 50 ns |
| join (cleaned) | **46 ns** | 138 ns | 452 ns |
| rel | **120 ns** | 168 ns | 188 ns |
| match | **17 ns** | 62 ns | 28 ns |
| glob `**/*.tn` | **17.4 ms** | 40.4 ms | 19.5 ms |
| peak RSS | **122 MB** | 216 MB | 232 MB |

What it took: clean / dir / base / stem in C (runtime/strings.h; a clean path is detected with
8-byte SWAR and shared, not copied), rel as Go's one-pass name compare instead of two `parts`
arrays (289 -> 120 ns), and for glob a new `fs.list_marked` (readdir's d_type, so no stat per
name: 68.7 -> 32 ms) plus listing each directory once for `**` followed by a pattern (-> 17.4 ms).

## flag (2026-10-03)

`tern run bench/std/run.tn -- flag`: build the parser and parse a 16-argument command line
(9 flags, a repeated one, an enum, two positionals) into an 8-field struct, 200k times.
Go: `flag.FlagSet` (no enums or short bundling: checked by hand); Rust: `clap` 4 derive, and
`lexopt` with a hand-written match (no help text, no derive). Parse: best of 7, interleaved.
The start-up rows run a minimal CLI (3 flags, `--port 9 --verbose a b`) 300 times
interleaved, each binary as 6 copies (a binary's peak RSS moves by a 16 KB page with
nothing but its file: the same program linked under two names can differ), median of each.

| | Tern | Go | Rust clap | Rust lexopt | Tern before |
|---|---|---|---|---|---|
| parse | **177 ns** | 831 ns | 7442 ns | 424 ns | 591 ns |
| minimal CLI binary | **149 KB** | 1.69 MB (-s -w) | 584 KB (stripped) | 319 KB | 210 KB |
| spawn to exit (median) | 1.27 ms | 1.77 ms | 1.29 ms | **1.26 ms** | 1.37 ms |
| peak RSS | 1.53 MB | 3.98 MB | 1.73 MB | **1.48 MB** | 1.66 MB |

A parse writes each flag straight into its field: `flag._layout(v)` is the struct's table
of fields (name, kind, an enum's variants, the field's index), a constant the compiler
writes into the program, and `flag._set(&out, field, i, x, s)` a setter it generates per
struct (one `switch` over the fields; an array field gets a push, an Option a `Some`).
590 -> ~195 ns for dropping the JSON round trip (building `{"port":9090,...}`, then
json.decode reading it back) and the schema scan on the first parse, with the Cli's notes in
one array instead of three maps; -> 177 with one value-conversion call site and byte loops
instead of `find` for `=` and `,`. On an Err (or --help) the struct is put back
from a copy taken first (a few retains).

Start-up (all programs): main runs on its Tern stack on the first thread instead of a thread
of its own (no thread start and join: ~35 us, a page), the heap region reserved is 8 GB, not
32 (unmapping it cost ~40 us at exit), string literals and the 256 one-byte strings are
static data instead of heap blocks made at start (a flag CLI made ~320), a size class's
first piece of the heap is 1 KB, not 4, and the signal stack is mapped, not malloc'd.
Functions only reached on the way to an error (every call is in a `return Err(...)`, or a
branch that ends in one) are compiled `cold`: placed after the rest, so --help text and error
messages don't sit between the code a run executes. Hello world: 1.20 ms, Rust 1.25, C 1.09
(Tern before: 1.30); 1.45 MB, Rust 1.45 MB.

Not closed: lexopt by ~10 us and three 16 KB pages of peak RSS. The pages are the parser's
code: a run touches about three more pages of program text than hello world does
(lexopt's code is mostly Rust's std, which a Rust hello already touches), and the kernel hashes each page it maps in
for code signing, which is most of the time gap. Laying the touched functions out together
(an ld64 order file listing them) saves one page in a test; Tern's runtime keeps two pages
Rust doesn't use (the main thread's heap state and the heap region's first page).

## gzip (2026-10-02)

`tern run bench/std/run.tn -- gzip`: ~40 MB of log lines from one LCG, gzip at levels 1 and 6
(MB/s of the input; checksum: compressed size) and gunzip, plus 20,000 2 KB pieces compressed
one by one (ns each). Go: compress/gzip (one writer, Reset); Rust: flate2 1 (default backend
miniz_oxide, encoder per piece). flate2 on zlib-rs measured once in a separate package (Cargo
unifies features): gzip1 536 MB/s (9.78 MB), gzip6 181 (5.94 MB), gunzip 1476, small 18.3 us.

| | Tern (libdeflate 1.26) | Go | Rust flate2 |
|---|---|---|---|
| gzip -1 | **623 MB/s**, 7.12 MB | 327, 7.89 MB | 491, 8.43 MB |
| gzip -6 | **227 MB/s**, 5.55 MB | 89, 5.65 MB | 128, 5.65 MB |
| gunzip | **2936 MB/s** | 623 | 963 |
| 2 KB piece | **14.3 us** | 30.7 | 15.9 |
| peak RSS | **89 MB** | 201 MB | 208 MB |

libdeflate is vendored (runtime/vendor/libdeflate) and built once per target into the cache like
zstd; each thread keeps one compressor (its last level) and one decompressor in the thread block
(making a level-6 compressor costs more than compressing 2 KB). gunzip starts from the member's
ISIZE (capped at deflate's ~1032x, so cut-short data can't ask for 4 GB: the wasm run caught
that) and doubles on LIBDEFLATE_INSUFFICIENT_SPACE.
The vendored libraries are compiled with -mno-outline: Apple clang's machine outliner (on for
arm64 even at -O3) had turned libdeflate's hot loops into calls to shared fragments (2 KB
pieces 16.2 -> 14.4 us). Tried for Tern programs too: bench/guard instruction counts didn't
move (within 0.25%), so programs keep the default.

## heap, pqueue, deque, bitset (2026-10-03)

bench/std's collections programs, run interleaved, best of 7, load ~10 (ms), with peak RSS
from `/usr/bin/time -l` (Go's varies from 54 to 68 MB with collection timing: its best of 14
runs). Go: container/heap, gammazero/deque (no deque in Go's std; the slice idiom
with a front insert took 3 minutes), bits-and-blooms/bitset. Rust: BinaryHeap (Reverse; tuples
for Dijkstra), VecDeque, fixedbitset. "Before" is the first version (2026-10-02, e8ef481).

| | Tern | before | Go | Rust |
|---|---|---|---|---|
| heap: 2M pushes, then pop all | **115** | 139 | 411 | 129 |
| Dijkstra, 1000 x 1000 grid | **29.3** | 32.8 | 108 | 32.2 |
| deque: window of 1000 over 20M, front push every 16th | 59.3 | 61.3 | 92 | **54.7** |
| bitset sieve to 100M, count, sum | **366** | 378 | 445 | **366** |
| peak RSS | **45 MB** | 64 MB | 54 MB | 62 MB |

Tern now leads Rust on heap, Dijkstra and memory, ties it on the sieve, and is behind on
the deque (8%); it leads Go everywhere. What it took:

- heap and pqueue are 4-ary (children of i at 4i+1 .. 4i+4): half the levels, and the four
  children share a cache line or two, so a pop walking down to a leaf takes about half the
  cache misses (the heap is memory-bound). Pop picks the best child with a pairwise tree (two
  independent compares, then one). heap 139 -> 115, Dijkstra 32.8 -> 29.3.
- A heap or queue that has held 4096 values gives its arrays back when pop empties it (an
  array otherwise keeps its capacity; Rust's BinaryHeap does too). Here the drained heap's
  16 MB block is reused by the deque's last doubling, as Go's collector frees it: RSS 64 -> 45.
- The deque doubles by appending a copy of its ring to itself: the values that had wrapped
  around also land right after the old end, so nothing moves and the array grows in place,
  where before it built a second buffer (deque section 27 -> 17 MB on its own).
- Codegen: `xs[i] OP= x` on an int or float element takes the element's address once (made
  unique, one bounds check) instead of a checked read and then a checked write: the sieve's
  `words[w] |= bit` runs 10% fewer instructions and ~3% fewer cycles. Applies to every
  program (`counts[k] += 1`).

The deque gap is the copy-on-write check on each write (`d.buf[i] = x` must know the ring isn't
shared): its acquire load (`ldapr`) keeps later loads from issuing early. Compiled with a
relaxed load instead, the deque section ties Rust (226 vs 225 M cycles), so that would be the
lever; it changes the runtime's memory model for every array write, so it's not done here.
Dropping bounds checks in the sift loops (by hand, in the C) saved 3.5% on the binary heap;
not pursued once the 4-ary heap led. Tried and dropped: growing the deque by 1.5x instead of
2x (wrap by compare, not mask): 4 MB less, 5% slower; checking bounds before the uniqueness
check: slower.

## url (2026-10-12: Tern, was C)

`tern run bench/std/run.tn -- url`: a million generated URLs (paths, queries, some escapes,
ports, user info, fragments), ns per URL, best of 5 runs, load ~10. Go: net/url; Rust: the
url crate (WHATWG, which also normalizes), with form_urlencoded for queries and escapes.

| | Tern | Go | Rust |
|---|---|---|---|
| parse (and read host, path, query, port) | **177** | 322 | 237 |
| format | **4** | 165 | 23 |
| resolve + format | **95** | 538 | 115 |
| query pairs | **79** | 195 | 100 |
| query_escape + unescape | **90** | 199 | 241 |
| peak RSS | **238 MB** | 529 MB | 496 MB |

Cycles per URL (2026-10-03, load-independent, `/usr/bin/time -l`): parse 819 vs Rust 999,
format 20 vs 105, resolve 393 vs 516, query 384 vs 462, escape 382 vs 1049.

The module is all Tern since 2026-10-12 (runtime/url.h and its six builtins are gone). Against
the C build, best of 7 interleaved, ns per URL: parse 172 vs 185, query 77 vs 83, resolve 90 vs
89 and escape 86 vs 87 (both 91/88 by median), peak RSS 250.6 MB for both; byte-identical
output on fuzzed URL-like strings (every part, format, resolve, query, escapes, the byte-level
functions). What it took: multi-piece and byte appends and string builders in the compiler
(86df667, ee9a7c4), simd.load_upto for 16-byte scans up to a string's end, query pairs walked
by offsets with no split array, and validate+decode fused into one pass.

The Url used to be a struct of decoded parts: format was 91 ns, resolve 206, and on a small
set that fits in cache format already matched Rust (91 vs 93 cycles). At a million URLs each
format touched five separate string blocks where Rust touches one. Now a Url is its text plus
five ints of positions, like Rust's: parse finds the positions in one pass (url._split) and,
when the text is already written as format would write it (lower-case scheme, nothing to
escape or drop), keeps the caller's string, so a parsed URL costs 48 bytes and format returns
the text itself (Rust's to_string copies). Other URLs go through the part-by-part parser and
are written once. resolve for a link with no scheme or host joins the base's text up to its
path with the merged path (url._resolve_path: one pass, each segment copied while it is
scanned) and the link's query and fragment. Parts are methods now (u.host(), u.path()) with
setters, and url.Parts + url.build for several at once. Checked against Go on 200k random
URL-like strings: every part, format, resolve, escapes, parse_query; and old vs
new on 500k parses, 300k random Parts and 400k resolves (only raw_path differs, by design:
Go's RawPath is the input as written, even when it is not a valid escaping).

## html (2026-10-12: Tern, was C)

`tern run bench/std/run.tn -- html`: a page of 1,000 users (a table row each with an
`{{#if}}`, `{{@index}}`, six values and an `{{#each}}` of tags) rendered from the program's
structs, 300 times; a one-line template with two values, a million times; escaping 1 MB of
text with an entity every ~25 bytes, 300 times. Best of 5, load ~14. Tern encodes the structs
with `json.encode` and renders that; Go: html/template `Execute` on the struct (it also escapes
by context); Rust: handlebars 6 (the same template syntax) on the struct through serde.

| | Tern | Go | Rust |
|---|---|---|---|
| page | **398 us** | 3389 us | 1893 us |
| one-line template | **264 ns** | 840 ns | 372 ns |
| escape | **1418 MB/s** | 662 MB/s | 672 MB/s |
| peak RSS | **5.6 MB** | 23.9 MB | 7.9 MB |

The module was C (runtime/html.h) until 2026-10-12. Against the C build, cycles
(`/usr/bin/time -l`, best of 3): escape 0.83 vs 1.47 G, one-line template 0.91 vs 1.18 G,
page 0.45 vs 0.53 G, render_file with a partial per row 2.01 vs 2.03 G (both mostly the stat
that notices a changed file); peak RSS 4.26 vs 5.16, 2.00 vs 2.03, 3.54 vs 5.23, 2.16 vs 2.15 MB. Same
output on 800,000 random templates and data and 15,000 template files with partials, except
where the C read past its buffer: it ran strtod on a root number's text, unbounded, so
`{{#if .}}` over data "1" could be false. What it took: values pushed once, after their
members (no field writes into the array), a 5-int value record, arrays sized up front with the
new `xs.reserve(n)` (growing by doubling faulted in fresh pages every render), and the
escaped length counted 16 bytes at a time so the output is allocated once.

## toml (2026-10-11: Tern, was C)

`tern run bench/std/run.tn -- toml`: a 9.7 MB Cargo.lock-like file of 40,000 packages from one
LCG, parsed into a dynamic value (json.Value / map[string]any / toml::Table), decoded into
structs, and the structs encoded (MB/s of the text); then a 1.2 KB service config (nested
tables, an inline table, arrays of tables, a date) decoded into a struct 20,000 times. Best of
5 interleaved runs, load ~10. Go: pelletier/go-toml v2.3 (the fastest Go TOML library); Rust:
toml 0.9.12 with serde.

| | Tern | Go | Rust |
|---|---|---|---|
| parse | **396 MB/s** | 167 | 209 |
| decode into structs | **528 MB/s** | 240 | 231 |
| encode structs | **510 MB/s** | 197 | 315 |
| config decode | **4.3 us** | 10.6 | 7.6 |
| peak RSS | **86 MB** | 110 | 318 |

Against the C parser it replaced (the same program built before the port, 5 runs interleaved
with the Tern one): parse 385 vs 354 MB/s, decode 526 vs 438, encode 507 vs 373, config
4.41 vs 4.39 us (a tie), peak RSS 86.3 vs 87.1 MB.

The module is Tern (library/std/toml/: parse.tn, emit.tn, write.tn), replacing runtime/toml.h.
It gives byte-identical results to the C parser on all 777 files of toml-test plus 311,000
mutated documents (values in toml-test's tagged form, plain JSON, and the JSON written back as
TOML), 63,000 random documents with wide tables, dotted keys and quoted/bare/escaped
spellings of one key (33,000 of them valid), and 200,000 random JSON documents written as
TOML. The first port ran parse 264 / decode 300 MB/s, config 5.4 us (C 390 / 474 / 4.1).
What closed the gap: a table with up to 8 members is a scan of its member list (the C did
this too); only bigger ones go in the document's hash index, which is made when first needed
(the first version hashed every key twice into one global table). Nodes became one [Node] of
three ints (kind, flags and the next member packed in one), with the key and value set when
the node is pushed (one push instead of four, two writes fewer per member). Keys, string
runs and JSON escaping scan 16 bytes at a time even near a string's end (the text goes on),
UTF-8 is checked 64 at a time, and key comparison and true/false/inf/nan are word compares.
JSON output appends the punctuation around a key or a string as one literal (`,"`, `":"`,
`","`). Two compiler changes help other programs too (bench/guard: words 8% fewer
instructions): `s += "lit"` (and a choice of literals) appends with its length known to
clang, and `s += t[a..b]` is inline. Memory: the TOML
writer's output starts at the JSON's size instead of 1.25x (it grows in place past that) and
its bracket table is one int per bracket plus a byte: 95 -> 86 MB.

## binary (2026-10-03)

`tern run bench/std/run.tn -- binary`: fixed-width records (a u16be, a u32be, a u64le and an
f64be; 100,000 of them, 2.2 MB) appended to a buffer, then read back at offsets and in order
(one length check a record in each language: `r.has(22)`, `len(b) < 22`, `remaining() < 22`);
varints of every length 1-10 bytes, and small ones (1-2 bytes, half zigzagged negatives),
500,000 each, appended then decoded. Each row repeats its work 20 times; millions of values a
second, best of 7 interleaved runs (load ~5: a spinning bluetoothd). Go: encoding/binary
(`Append*`, byte-order getters, `Uvarint`/`Varint`); Rust: the bytes crate (`BufMut` on a
`Vec<u8>`, `Buf` on a `&[u8]`) and prost 0.13's varints.

| | Tern | Go | Rust |
|---|---|---|---|
| fixed-width put | **773** | 205 | 672 |
| fixed-width get at offsets | 1343 | 727 | **1473** |
| fixed-width Reader | 1908 | 1336 | **2548** |
| varint put, 1-10 bytes | **359** | 167 | 171 |
| varint get, 1-10 bytes | **268** | 143 | 129 |
| varint put, small | **1270** | 799 | 769 |
| varint get, small | **1809** | 493 | 597 |
| peak RSS | **18.0 MB** | 46-155 | 22-23 |

Beats Go on every row; Rust leads the two fixed-width read rows. There Tern's loop has no
checks left (`has` lets clang drop them) but LLVM's strength reduction gives each of the four
loads its own base pointer, and inlined into the benchmark's large main those spill; Rust
moves one slice pointer and loads at constant offsets (isolated: 24 vs 15 instructions a
record). Varints: up to 8 bytes gathered or spread in one register with three shift-and-mask
steps (no byte loop, no mispredicts on varying lengths), 1-2 bytes a test each. Writer: n and
capacity in registers, a copied Writer caught by keeping the buffer's length equal to n (one
store a put), growth 2x / 8x past 64 KB with the old block returned warm, and the grow call
values-in values-out and nothrow, so nothing in a put loop escapes (705 -> 553M cycles).
Found on the way: `int(float)`'s range check loaded two float constants a call; it is now one
shift and compare on the bits (runtime/panic.h).
