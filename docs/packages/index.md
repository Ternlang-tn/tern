# Packages

These are Tern's first-party packages: maintained with the language, but not part of the
[standard library](../std/index.md). A program imports one by name, like a standard module
(`import roost`), with nothing to install; they ship in the checkout under `library/NAME/`.
They are written the way any [third-party package](../tour/12-modules.md) is, and roost,
openapi and sentry are planned to move to repositories of their own, fetched with
`tern add`.

| Package | What it's for |
|---|---|
| [roost](roost.md) | A web framework on the `http` engine: routing, middleware, WebSockets, SSE, static files, uploads, validation, rate limits, metrics |
| [sqlite](sqlite.md) | SQLite databases with bound parameters and typed row reading |
| [pg](pg.md) | A PostgreSQL client with a connection pool shared by tasks |
| [redis](redis.md) | A Redis client with automatic pipelining |
| [migrate](migrate.md) | Schema migrations for PostgreSQL and SQLite from numbered .sql files: up, down, status, locking |
| [sqlgen](sqlgen.md) | Typed Tern functions generated from SQL queries, checked against PostgreSQL or SQLite (like sqlc) |
| [auth](auth.md) | JSON Web Tokens and signed-cookie sessions |
| [openapi](openapi.md) | OpenAPI 3.1 documents, Swagger UI and a typed TypeScript client from roost routes described with Tern types |
| [sentry](sentry.md) | Error reporting to Sentry: runtime errors with stack traces, request data, breadcrumbs |

Two more have no page yet; their API is the comment at the top of their source:
`grpc` (gRPC over HTTP/2, `library/grpc/grpc.tn`) and `queue` (a client for the ternq
broker, `library/queue/queue.tn`). `tern guide NAME` prints any package's API.
