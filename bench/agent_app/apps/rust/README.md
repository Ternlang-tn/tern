# Link shortener API

Rust (axum, tokio) with SQLite (bundled; nothing else needs to run). Needs a Rust
toolchain (1.95 or newer tested) and a C compiler, on macOS or Linux.

    ./build.sh   # optimized release build
    ./start.sh   # serve in the foreground

| Variable     | Default  | Meaning |
|--------------|----------|---------|
| `PORT`       | `8080`   | listen port, all interfaces |
| `DB_PATH`    | `app.db` | SQLite file, created on startup |
| `APP_SECRET` | dev value | signs login tokens; **set it in production** |

## Tests

    cargo test

Unit tests cover tokens; `tests/api.rs` runs the server on a random port and
exercises every route, including exact click counts under concurrent requests.

## Redirects and click counting

One thread owns the only writing SQLite connection. Redirects queue their slug to
it; everything queued at that moment is applied as one transaction
(`UPDATE ... SET clicks = clicks + n ... RETURNING url`), and the 302s are sent
after the commit. There is no URL cache to fall out of date and no in-memory
counter to flush.

The database uses WAL with `synchronous=NORMAL`. A crash or kill of the server
loses no click whose redirect was sent. A power failure or OS crash can lose the
most recent commits (the database stays consistent). A request that was committed
but whose response never reached the client is still counted.

Run one server process per database for best performance.

## Choices where the spec is silent

- Passwords: Argon2id, at most half the cores hashing at once.
- Tokens: HMAC-SHA256, valid for 30 days.
- `HEAD /{slug}` redirects without counting a click.
- The slug `healthz` is reserved (409). URLs are limited to 8 KiB, without
  control characters. Bodies are limited to 64 KiB (413).
- A JSON body that is not an object is a 400.
