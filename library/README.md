# library/

Tern code that programs import by name. The compiler looks for `import NAME` in this order:

1. `library/std/NAME.tn`: the standard library
2. `library/NAME/`: a first-party package (every `.tn` file in the directory is one module)
3. the program's own directory
4. `deps/NAME/`, fetched by `tern get` from the project's `tern.mod`

| Directory | What it is |
|---|---|
| `std/` | the standard library: fs, os, json, math, random, time, fmt, testing, task, net, http, tls, crypto, log, re, html |
| `sqlite/` | SQLite: bound parameters, rows into structs, per-thread connections (links the system libsqlite3) |
| `pg/` | a PostgreSQL client: pooled connections, bound parameters, rows into structs, transactions |
| `redis/` | a Redis / Valkey client: pooled connections, commands, pipelines, pub/sub |
| `migrate/` | schema migrations for PostgreSQL and SQLite: numbered .sql files, up / down / status, locking |
| `sqlgen/` | typed Tern functions generated from SQL queries, checked against PostgreSQL or SQLite |

The first-party packages live here rather than in `std/` so the standard library stays
small. roost, auth, grpc, queue, openapi and sentry are packages of their own
(Ternlang-tn/NAME, `tern add NAME`); this checkout's `tern.mod` lists them for its tests and
docs. A package is the model for third-party ones: a package is a directory
of `.tn` files, and each file's header comment documents its functions (that comment is
also what `llms-full.txt` and LLMs read). Most have a page in `docs/packages/` too.

C functions behind a module (in `runtime/*.h`) are registered in
`compiler/checker/tables.tn`. See AGENTS.md for how to add a module or a function.
