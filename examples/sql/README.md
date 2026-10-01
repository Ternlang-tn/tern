# SQL: migrations and typed queries

- `migrations/`: the schema, as numbered `.sql` files ([migrate](../../docs/packages/migrate.md)).
- `queries.sql`: the queries the app runs, each under a `-- name:` line.
- `users_db.tn`: the typed functions [sqlgen](../../docs/packages/sqlgen.md) wrote from them.
- `app.tn`: migrates `app.db` and calls the generated functions: `tern run app.tn`.

The commands (SQLite here; `--db postgres://...` or `DATABASE_URL` for PostgreSQL):

```sh
tern migrate --db sqlite:app.db status
tern migrate --db sqlite:app.db new add_posts
tern sqlgen --db sqlite:app.db queries.sql -o users_db.tn --migrations migrations
tern sqlgen --db sqlite:app.db queries.sql -o users_db.tn --migrations migrations --check
```

`migrate.tn` and `gen.tn` are the same commands as programs of your own, through
`migrate.cli` and `sqlgen.cli`.
