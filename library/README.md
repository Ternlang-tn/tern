# library/

Tern code that programs import by name. The compiler looks for `import NAME` in this order:

1. `library/std/NAME.tn`: the standard library
2. `library/NAME/`: a first-party package (every `.tn` file in the directory is one module)
3. the program's own directory
4. `deps/NAME/`, fetched by `tern get` from the project's `tern.mod`

| Directory | What it is |
|---|---|
| `std/` | the standard library: fs, os, json, math, random, time, fmt, testing, task, net, http, tls, crypto, db, log |
| `web/` | an axum-style web framework on tasks: routing, middleware, WebSockets, SSE, static files, an HTTP client |
| `pg/` | a PostgreSQL client: pooled connections, bound parameters, rows into structs, transactions |
| `redis/` | a Redis / Valkey client: pooled connections, commands, pipelines, pub/sub |
| `queue/` | a client for ternq, the message queue broker in `examples/queue/` |
| `auth/` | JSON Web Tokens (HS256) and signed-cookie sessions for web apps |

The first-party packages live here rather than in `std/` so the standard library stays
small, and so they serve as the model for third-party packages: a package is a directory
of `.tn` files, and each file's header comment documents its functions (that comment is
also what `llms-full.txt` and LLMs read). Most have a page in `docs/std/` too.

C functions behind a module (in `runtime/*.h`) are registered in
`compiler/checker/tables.tn`. See AGENTS.md for how to add a module or a function.
