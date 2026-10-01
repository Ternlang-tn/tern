# compress

The `compress` module compresses bytes with [zstd](https://facebook.github.io/zstd/): fast
to compress, very fast to decompress, and smaller than gzip at the same speed. zstd is built
into Tern (the official library, vendored), so there is nothing to install, and it's linked
into a program only when the program imports `compress`. It works on every target,
WebAssembly included.

```tern
import compress

fn main():
    text = "a line of a log file, much like the one before it\n" * 1000
    packed = compress.zstd(text, 3)
    print(len(text), "->", len(packed))
    match compress.unzstd(packed):
        Ok(back):
            print(back == text)
        Err(e):
            print(e)
```

```output
50000 -> 70
true
```

## Functions

| Function | What it does |
|---|---|
| `compress.zstd(data str, level int) str` | One zstd frame holding `data`, with its size in the frame header. |
| `compress.unzstd(data str) Result[str, str]` | The bytes of every zstd frame in `data`, in order. |
| `compress.unzstd_max(data str, max_out int) Result[str, str]` | The same, but `Err` as soon as the output passes `max_out` bytes. |
| `compress.zstd_bound(n int) int` | The most bytes `compress.zstd` of `n` bytes can produce. |
| `compress.error() str` | Why the last `unzstd` failed (`""` after a success). |

Both sides take and return a `str`, which holds any bytes, zeros included: a file read with
`fs.read`, a request body, a `[byte]` converted with `.to_str()`.

## Levels

Level 3 is zstd's default and a good choice for most data. Levels 1 to 19 trade speed for
size (19 is several times slower to compress than 3 and a little smaller); 20 to 22 use much
more memory. Negative levels are faster still and compress less. A level outside zstd's range
is clamped to it, and every level decompresses at the same speed.

## Decompressing

`unzstd` reads frames whether or not they record their size: the frames the `zstd` command
writes while streaming from a pipe, other libraries' streaming encoders, and several frames
one after another (it returns their bytes joined). Input that isn't whole zstd frames gives
an `Err`:

```tern
import compress

fn main():
    print(compress.unzstd("not zstd at all"))
    packed = compress.zstd("hello, hello, hello", 3)
    print(compress.unzstd(packed[..len(packed) - 2]))
```

```output
Err("compress: unzstd: not zstd data")
Err("compress: unzstd: truncated zstd data")
```

### Untrusted input

A few bytes of zstd can expand to gigabytes. When the data comes from outside (a request
body, an upload), use `unzstd_max` with the largest result you are willing to hold. It stops
as soon as the output passes the limit, before it is all in memory:

```tern
import compress

fn main():
    bomb = compress.zstd("0" * 10_000_000, 19)
    print(len(bomb))
    print(compress.unzstd_max(bomb, 1_000_000))
```

```output
326
Err("compress: unzstd: too large")
```

## Limits

A `str` holds up to 4GB, so that is the most either side can be. In a task, a call runs on
the task's thread: a very large input holds up that core's other tasks briefly, as a big
file read does. Wrap it in `task.blocking` if that matters.
