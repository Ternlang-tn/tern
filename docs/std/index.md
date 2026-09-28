# Standard library

Tern ships a small standard library: nine modules for formatting, math, random numbers,
time, the process environment, files, JSON, SQLite, and web servers. This page explains how
to import them, lists what each one is for, shows which functions need no import at all,
and says which modules work on which platforms.

## Importing a module

`import name` makes a module's functions and types available as `name.thing`:

```tern
import fmt
import math

fn main():
    area = math.pi() * 2.0 * 2.0
    print("area:", fmt.fixed(area, 2))
```

```output
area: 12.57
```

`from name import a, b` brings chosen names in so you can use them without the prefix. You
can mix both forms:

```tern
import json
from fmt import thousands, pad_left
from http import Request, query_param

fn main():
    req = Request("GET", "/search", "q=tern&page=2", {}, "")
    page = query_param(req, "page").to_int(1)
    print(pad_left(thousands(page * 1500), 8, " "), json.encode([page]))
```

```output
   3,000 [2]
```

Imports go at the top level of a file, usually first. A module that is never imported
costs nothing: SQLite, for example, is linked only into programs that `import db`.

The standard library is ordinary Tern modules in the `std/` directory of the compiler, so
`import models` looks in `std/` before it looks next to your program. Don't name your own
modules after the standard ones. See [Modules and packages](../tour/12-modules.md) for how
your own modules work.

## The modules

| Module | What it's for |
|---|---|
| [fmt](fmt.md) | Fixed decimals, padding, digit grouping, money (f-strings have no format specs) |
| [math](math.md) | Square roots, rounding, logarithms, powers, trigonometry, pi |
| [random](random.md) | Fast pseudo-random ints and floats (not for cryptography) |
| [time](time.md) | Wall-clock time in seconds or milliseconds, and sleeping |
| [os](os.md) | Command-line arguments, environment variables, exit codes |
| [fs](fs.md) | Reading and writing files, listing and making directories |
| [json](json.md) | Encoding any value to JSON, and decoding JSON into typed values |
| [db](db.md) | SQLite databases with bound parameters and typed row reading |
| [http](http.md) | An HTTP/1.1 server, plus request and response helpers |

Each page lists every function with its signature, what it does at the edges (empty input,
missing files, bad JSON), and a tested example.

## Builtins: no import needed

Some functions are part of the language, not a module. They need no import, and their
names are reserved (you can't define your own `fn get`):

```text
print len push pop copy abs min max sqrt float int str chr
find contains starts_with ends_with replace trim upper lower split join
to_int to_float byte repeat
get remove keys values
map filter sort_by
json_quote url_decode is_null
```

They are documented on the [builtin functions](../builtins.md) page. Like any function, they
can be called with method syntax: `s.upper()` is `upper(s)`, and `xs.push(v)` is `push(&xs, v)`.

The same rule works for module functions whose first parameter has a module type:
`d.exec(sql, params)` calls `db.exec(d, sql, params)`, because `d` is a `db.Db`.

```tern
import db

fn main():
    d = db.open(":memory:")
    d.exec("CREATE TABLE notes (body TEXT)", [])
    db.exec(d, "INSERT INTO notes (body) VALUES (?)", ["same call"])
    print(d.query("SELECT body FROM notes", []))
```

```output
[{"body": "same call"}]
```

## Platform availability

Most modules work everywhere Tern runs. The exceptions are the two that depend on the
operating system:

| Module | macOS / Linux | iOS | Android | WebAssembly |
|---|---|---|---|---|
| fmt, math, random, time, json | yes | yes | yes | yes |
| os, fs | yes | yes | yes | yes, inside the directories the host grants |
| db | yes | yes (SQLite from the SDK) | no (the NDK has no SQLite) | no |
| http | yes | yes | yes | `http.serve` no; the helpers yes |

Using `db` or `http.serve` on a target that lacks it is a compile error, not a runtime
surprise:

```text
$ tern build --target wasm app.tn
app.tn:1: error: `import db` (SQLite) is not available on wasm
1 error(s); not compiled.
```

On wasm, the `http` module's plain functions (`http.text`, `http.query_param`,
`http.match`, ...) still work, so request-handling code can be shared and tested; only the
server itself is missing. A wasm program can only reach the directories its host
grants: `ternc run --target wasm` grants the current directory and `/tmp`; with
`wasmtime`, pass `--dir`. See the
[WebAssembly guide](../guides/wasm.md) and [iOS and Android](../guides/mobile.md) for details.

## What is not in the standard library

There is no HTTP client, TLS, regular expressions, date parsing or formatting, or
compression. For those, call a C library directly (see
[Calling C](../guides/c-interop.md)). The `task` module (long-running tasks and channels)
is still being built and is not documented here yet.
