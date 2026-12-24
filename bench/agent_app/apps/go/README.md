# Link shortener

A JSON API in Go with SQLite storage. Building needs Go and a C compiler.

```sh
./build.sh    # builds bin/server
./start.sh    # serves in the foreground
```

| Variable | Default | |
|---|---|---|
| `PORT` | `8080` | listen port |
| `DB_PATH` | `app.db` | SQLite file, created on startup |
| `APP_SECRET` | development value | signs login tokens; set it in production |

## Tests

```sh
go test ./...
go test -race ./...
```

## Click counting

`GET /{slug}` queues the click to a single writer, which commits everything
queued in one transaction (group commit). The 302 is sent after that commit, so
counts are exact and visible at once. SQLite runs in WAL mode with
`synchronous=NORMAL`: a killed or crashed server loses no answered click, but
a power failure or kernel crash can lose the last commits. The database stays
consistent either way.

Run one server process per database file.

## Choices where the spec is silent

- `HEAD /{slug}` redirects without counting a click.
- The slug `healthz` answers 409, because `GET /healthz` would hide it.
- Tokens are HS256 JWTs, valid for 7 days. Passwords are hashed with Argon2id.
- URLs are limited to 8 KiB and request bodies to 64 KiB (413).
- A JSON field of the wrong type answers 400.
