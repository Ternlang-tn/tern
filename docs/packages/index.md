# Packages

These are Tern's first-party packages: maintained with the language, but not part of the
[standard library](../std/index.md). Two kinds:

- `roost`, `auth`, `openapi`, `sentry`, `grpc`, `ternq`, `pg`, `migrate` and `sqlgen` live
  in repositories of their own. `tern add roost` puts one in your project's `tern.mod` and
  fetches it into `deps/` (an installed Tern carries a copy of each, so this works
  offline). The web template (`tern new NAME --template web`) adds roost, auth and migrate
  for you, and the `tern migrate` and `tern sqlgen` commands run Tern's own copies.
- `sqlite` and `redis` are packages too, but for now they come with Tern, because the
  runtime works closely with them: a program just imports them.

They're written the way any package is: see [Writing and publishing a
package](../guides/publishing-packages.md) to make your own.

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

Two more have no page yet; their API is the comment at the top of their source, in
`deps/grpc/grpc.tn` and `deps/ternq/ternq.tn` once added: `grpc` (gRPC over HTTP/2) and
`ternq` (a durable message queue: the client, and the server to build). `tern guide NAME` prints any package's API.
ternq's name is new: with Tern 0.0.10 or older, add it by address:
`tern add ternq https://github.com/Ternlang-tn/ternq.git`.
