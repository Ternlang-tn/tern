# Link shortener

A JSON API written in [Tern](https://ternlang.dev) on SQLite (the API is in `SPEC.md`).

## Run

    ./build.sh      # fetches packages into deps/ if missing, builds build/server
    ./start.sh      # serves in the foreground

| Variable | Default | |
|---|---|---|
| `PORT` | `8080` | |
| `DB_PATH` | `app.db` | SQLite file, created with its schema on startup |
| `APP_SECRET` | a development value (with a warning) | signs login tokens (HS256); set it in production |

Needs `tern` 0.0.11 or later, a C compiler (clang) and the system's libsqlite3.

## Test

    tern test

Checks the validation rules, then the API over a real server on a free port with a fresh
database, including 2000 concurrent redirects with exact counts.

## Layout

    main.tn            starts the server
    app/app.tn         settings, opening the database
    app/handlers.tn    routes and handlers
    app/validate.tn    what a request may say
    app/store.tn       schema and SQL
    app_test.tn        tests

Packages: `roost` (routing, HTTP server), `auth` (JWT), and the standard library's
`sqlite`, `crypto` (Argon2id), `json`.

## Redirects and click counts

`GET /{slug}` does one indexed read and queues `clicks = clicks + 1` (`sqlite.exec_later`).
Queued clicks are committed together in one transaction about every 50 ms, so a redirect
doesn't wait for a write. The increment is done by SQLite, so concurrent requests can't lose
counts. The `/api/links` reads commit the queue first, so they include every click already
answered. SIGINT and SIGTERM drain requests and commit the queue.

What can be lost: a hard kill or crash (`kill -9`) loses the clicks not yet committed,
normally those of the last 50 ms or so (more if the database stays locked by another
process). The database runs in WAL mode with `synchronous=NORMAL`, so a power cut or OS
crash can also lose recently committed writes, without corrupting the file. Accounts and
links are committed before their request is answered. `HEAD` requests aren't counted.

## Choices where the spec is silent

- Login tokens last 24 hours.
- The slug `healthz` can't be taken (409): the health route would hide it.
- A body that is valid JSON but not an object is a 400.
- Emails are stored in lower case (ASCII case folding).
