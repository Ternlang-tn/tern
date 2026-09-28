# pg

The `pg` module is a PostgreSQL client for tasks: a pool of connections that any number of
tasks share, parameters sent separately from the SQL (no injection), rows decoded into
your structs through JSON, and transactions that belong to the task that started them. It
speaks the PostgreSQL protocol directly (no libpq), logs in with SCRAM-SHA-256, and can
use TLS.

```tern check
import json
import pg

struct User:
    id: int
    name: str
    email: str

fn main():
    db = pg.pool("postgres://app:secret@localhost:5432/app", 16)
    if not db.ok():
        print("can't connect:", pg.error())
        return
    db.exec("CREATE TABLE IF NOT EXISTS users (id serial PRIMARY KEY, name text, email text)", [])
    db.exec("INSERT INTO users (name, email) VALUES ($1, $2)", ["Ada", "ada@example.com"])
    users: [User] = []
    json.decode(db.query_json("SELECT id, name, email FROM users ORDER BY id", []), &users)
    for u in users:
        print(u.id, u.name)
```

## Connecting

```text
fn pool(url: str, size: int) Pool
fn connect(url: str) Pool            pool(url, 1)
fn ok(p: Pool) bool
fn close(p: Pool)
fn error() str
```

The URL is `postgres://user:password@host:port/database`, with `?sslmode=require` (TLS)
or `?sslmode=verify-full` (TLS, and the server's certificate must match the host) if the
program also does `import tls`. Characters like `@` in a password are written `%40`.

A pool holds up to `size` connections. The first one opens right away, so `p.ok()` tells
you whether the URL and password work (and `pg.error()` why not); the rest open when
enough tasks need them at once. A task that finds every connection busy waits (only that
task) until one is free. A connection the server closes (a restart, an idle timeout) is
noticed on its next use and replaced. `close` closes the idle connections. A `Pool` value
is a handle: copy it into as many tasks and closures as you like.

## Queries

```text
fn exec(p: Pool, sql: str, params: [str]) int
fn query(p: Pool, sql: str, params: [str]) [{str: str}]
fn query_json(p: Pool, sql: str, params: [str]) str
fn query_row_json(p: Pool, sql: str, params: [str]) str
```

Parameters are `$1`, `$2`, ... in the SQL and strings in `params`; PostgreSQL converts each
to its column's type (`"42"` to an int, `"true"` to a bool). Every statement is prepared
the first time a connection runs it and reused after that, so a repeated query costs one
round trip.

- `exec` returns the number of rows the statement changed (or returned, for a SELECT), or
  -1 if it failed.
- `query` returns the rows as maps with every value as text; NULL is `""`.
- `query_json` returns the rows as a JSON array with typed values: integers, floats and
  numerics as numbers, booleans as `true`/`false`, NULL as `null`, everything else as a
  string. `json.decode` then fills an array of structs, matching columns to fields by name
  (use `AS "fieldName"` for a field whose name has capitals, since PostgreSQL folds
  unquoted names to lowercase). A NULL leaves the field at its zero value.
- `query_row_json` returns just the first row as a JSON object, or `"null"` if there is
  none (then `json.decode` returns false).

When a statement fails, `exec` returns -1, the query functions return no rows, and
`pg.error()` has the server's message with its SQLSTATE code, like
`ERROR 23505: duplicate key value violates unique constraint "users_pkey" (Key (id)=(1) already exists.)`.
After a success, `pg.error()` is `""`.

## Transactions

```text
fn begin(p: Pool) bool
fn commit(p: Pool) bool
fn rollback(p: Pool) bool
```

A transaction belongs to the task that starts it. From `begin` (or any statement that
leaves the connection inside a transaction, such as `exec("BEGIN", [])`) until `commit` or
`rollback`, that task's statements all run on the same connection, and no other task can
use it, even while the task waits on a channel or a socket in the middle. Other tasks keep
using the rest of the pool.

```tern check
import pg

fn transfer(db: pg.Pool, src: str, dst: str, amount: str) bool:
    db.begin()
    a = db.exec("UPDATE accounts SET balance = balance - $1 WHERE id = $2 AND balance >= $1", [amount, src])
    if a != 1:
        db.rollback()
        return false
    db.exec("UPDATE accounts SET balance = balance + $1 WHERE id = $2", [amount, dst])
    return db.commit()

fn main():
    db = pg.pool("postgres://app:secret@localhost/app", 8)
    print(transfer(db, "1", "2", "100"))
```

## Performance

One client thread, 256 tasks sharing 16 connections, against PostgreSQL 17 on the same
machine, TechEmpower-style (see `bench/std/results.md` for the method and machine load):

| requests/s | Tern pg | Rust tokio-postgres | Go pgx | Rust sqlx |
|---|---|---|---|---|
| one query | 165,732 | 153,343 | 131,983 | 50,958 |
| 20 queries | 8,132 | 7,527 | 6,402 | 2,518 |
| 20 queries + 20 updates | 3,424 | 3,069 | 2,917 | 1,234 |
| client CPU per statement | 6.2 us | 6.7 us | 7.9 us | 19.8 us |
