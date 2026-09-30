# Standard library

Tern ships a standard library for the programs people write most: formatting, math, time,
files and processes, JSON, logging, cryptography, SQLite, and web services with TLS,
PostgreSQL and Redis. This page explains how to import modules, lists what each one is for,
shows which functions need no import at all, and says which modules work on which platforms.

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
costs nothing: SQLite, for example, is linked only into programs that `import sqlite`.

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
| [time](time.md) | Clocks, sleeping, RFC 3339 and strftime formatting and parsing, dates, durations |
| [os](os.md) | Arguments, environment, exit codes, stdin / stderr, subprocesses, signals |
| [fs](fs.md) | Files and directories: whole-file and line-by-line reading, stat, rename, errors |
| [json](json.md) | Encoding any value to JSON, and decoding JSON into typed values |
| [re](re.md) | Regular expressions in linear time: search, groups, validate, replace, split |
| [log](log.md) | Leveled, structured logs (logfmt, JSON or text) on stderr |
| [crypto](crypto.md) | SHA-2, HMAC, Argon2id password hashing, PBKDF2, secure random, base64, hex, UUIDs |
| [html](html.md) | HTML escaping and templates that escape by default |
| [http](http.md) | An HTTP/1.1 server, plus request and response helpers |

And first-party packages, imported the same way:

| Package | What it's for |
|---|---|
| [roost](roost.md) | A web framework on tasks: routing, middleware, WebSockets, SSE, static files, uploads, rate limits, metrics, an HTTP client |
| [tls](tls.md) | TLS connections, `https://` in the web client, HTTPS servers |
| [auth](auth.md) | JSON Web Tokens and signed-cookie sessions |
| [sentry](sentry.md) | Error reporting to Sentry: runtime errors with stack traces, request data, breadcrumbs |
| [sqlite](sqlite.md) | SQLite databases with bound parameters and typed row reading (was the std module `db`) |
| [pg](pg.md) | A PostgreSQL client with a connection pool shared by tasks |
| [redis](redis.md) | A Redis client with automatic pipelining |
| [openapi](openapi.md) | OpenAPI 3.1 documents, Swagger UI and a typed TypeScript client from web routes described with Tern types |
| [migrate](migrate.md) | Schema migrations for PostgreSQL and SQLite from numbered .sql files: up, down, status, locking |
| [sqlgen](sqlgen.md) | Typed Tern functions generated from SQL queries, checked against PostgreSQL or SQLite (like sqlc) |

Each page lists every function with its signature, what it does at the edges (empty input,
missing files, bad JSON), and a tested example.

## Builtins: no import needed

Some functions are part of the language, not a module. They need no import. Your own
functions may share their names; see [builtin names](../reference.md#20-builtin-names):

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
`d.exec(sql, params)` calls `sqlite.exec(d, sql, params)`, because `d` is a `sqlite.Db`.

```tern
import sqlite

fn main():
    d = sqlite.open(":memory:")
    d.exec("CREATE TABLE notes (body TEXT)", [])
    sqlite.exec(d, "INSERT INTO notes (body) VALUES (?)", ["same call"])
    print(d.query("SELECT body FROM notes", []))
```

```output
[{"body": "same call"}]
```

## Platform availability

Most modules work everywhere Tern runs. The exceptions depend on the operating system
(sockets, SQLite, OpenSSL):

| Module | macOS / Linux | iOS | Android | WebAssembly |
|---|---|---|---|---|
| fmt, math, random, time, json, re, log, crypto, html | yes | yes | yes | yes |
| os, fs | yes | yes | yes | yes, inside the directories the host grants |
| sqlite | yes | yes (SQLite from the SDK) | no (the NDK has no SQLite) | no |
| migrate | yes | yes | no (uses sqlite) | no |
| sqlgen | yes | yes | no (uses sqlite) | no |
| http | yes | yes | yes | `http.serve` no; the helpers yes |
| web, pg, redis, auth, sentry | yes | yes | yes | no (no sockets) |
| tls | yes (aws-lc, built in) | yes (aws-lc, built in) | yes (aws-lc, built in) | no |

Using `sqlite` or `http.serve` on a target that lacks it is a compile error, not a runtime
surprise:

```text
$ tern build --target wasm app.tn
app.tn:1: error: `import sqlite` is not available on wasm
1 error(s); not compiled.
```

On wasm, the `http` module's plain functions (`http.text`, `http.query_param`,
`http.match`, ...) still work, so request-handling code can be shared and tested; only the
server itself is missing. A wasm program can only reach the directories its host
grants: `tern run --target wasm` grants the current directory and `/tmp`; with
`wasmtime`, pass `--dir`. See the
[WebAssembly guide](../guides/wasm.md) and [iOS and Android](../guides/mobile.md) for details.

## What is not in the standard library

There are no regular expressions, compression (other than the web server's gzip), or
MySQL client yet. For those, call a C library directly (see
[Calling C](../guides/c-interop.md)).
