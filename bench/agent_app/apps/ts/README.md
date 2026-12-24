# Link shortener API

TypeScript on Node 24+, Fastify, SQLite (better-sqlite3).

## Run

    ./build.sh    # installs dependencies if needed, compiles to dist/
    ./start.sh    # serves in the foreground
    npm test      # type check and tests (after ./build.sh)

| Variable     | Default                        | Meaning              |
|--------------|--------------------------------|----------------------|
| `PORT`       | `8080`                         | Listen port          |
| `DB_PATH`    | `app.db`                       | SQLite file          |
| `APP_SECRET` | a development value (warns)    | Signs login tokens   |

Set `APP_SECRET` in production.

## Redirects and click counts

Targets are cached in memory. Clicks arriving in the same event-loop turn are summed and
committed in one transaction, and the 302s are sent only after the commit. An answered
redirect is therefore already counted, and a process crash loses none of them. The database
runs in WAL mode with `synchronous=NORMAL`, so a power failure or OS crash can lose the
most recent commits. If a commit fails, those requests get a 500.

Run one server process per database file: deleting a link invalidates only that process's cache.

## Choices where the spec is silent

- Tokens are HMAC-SHA256 signed and last 30 days. Passwords use scrypt (N=2^15, r=8, p=3).
- The slug `healthz` answers 409, since the health check would shadow it.
- `HEAD /{slug}` returns the redirect without counting a click.
- Characters not allowed in a header are percent-encoded in `Location`.
