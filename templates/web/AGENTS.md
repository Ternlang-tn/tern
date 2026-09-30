# AGENTS.md

This project is written in **Tern**, a compiled, statically typed language that looks like
Python but isn't. Don't write it from memory of Python.

- Before writing code: `tern guide short` (the rules that differ from Python), and
  `tern guide TOPIC` for a section (strings, maps, arrays, structs, enums, closures, ...).
- Before calling a library: `tern guide NAME` prints its API (web, auth, sqlite, json, os,
  migrate, ...). Don't guess function names.
- After every change: `tern check --json main.tn` (fix every error; follow each `hint`),
  then `tern test`. Both must pass before you're done. `tern fmt` for the layout.

## This project

- `public/` is the front end: static files served at `/`, calling the JSON API under `/api`.
- `main.tn` starts the server; everything else is the `app` module in `app/` (every `.tn`
  file in a directory is one module; files in it see each other's names without imports).
- Add a route: a handler `fn name(a: App, req: web.Request) web.Response` in
  `app/handlers.tn`, its line in `routes`, request/response structs in `app/models.tn`,
  and its SQL in `app/store.tn`. Add a test in `app_test.tn` that calls it through `send`.
- Change the schema: a new file `migrations/NNNN_what.sql` with `-- migrate:up` and
  `-- migrate:down` sections (never edit one that has run). It's applied at startup.
- Settings come from the environment (`os.env(NAME, default)` in `app/app.tn`); secrets
  never go in the code.
- Other packages: `tern search WORD`, then `tern add NAME` (writes `tern.mod`, fetches into
  `deps/`). Prefer the standard library and the first-party packages (web, auth, pg, redis,
  migrate, sqlgen, openapi, sentry) when they cover it.

## Tern habits to avoid

No `None`/null (use `Option[T]`), exceptions (use `Result[T, E]` and `?`), classes (structs
plus functions; `fn f(x: Note)` makes `x.f()` work), tuples destructuring, globals,
`range()` (`for i in 0..n:`), `append` (`push`), list comprehensions, or implicit int/float
mixing. Parameters are read-only unless declared `mut` and passed with `&`. Assignment
copies values.
