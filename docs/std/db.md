# db

The `db` module uses SQLite, the embedded SQL database, through the system's SQLite
library. You open a database file, run statements with `exec`, and read rows either as
maps of strings with `query` or straight into your own structs with `query_into`. This page
covers the four functions, how parameters are bound, what happens on errors, and how
connections work across threads and web requests.

```tern
import db

struct Todo:
    id: int
    title: str
    done: bool

fn main():
    d = db.open(":memory:")
    d.exec("CREATE TABLE todos (id INTEGER PRIMARY KEY, title TEXT, done INTEGER)", [])
    id = d.exec("INSERT INTO todos (title, done) VALUES (?, ?)", ["write docs", "0"])
    todos: [Todo] = []
    d.query_into("SELECT id, title, done FROM todos", [], &todos)
    print(id, todos)
```

```output
1 [Todo{id: 1, title: "write docs", done: false}]
```

SQLite is linked only into programs that `import db`. It is available on macOS, Linux, and
iOS, but not on Android (the NDK doesn't ship it) or WebAssembly; importing `db` there is
a compile error.

## The Db type

```text
struct Db:
    handle: int
```

A `db.Db` names an open database. It is a small handle, so copying it is free and every
copy refers to the same database. That is also why a read-only parameter `d: db.Db` can
still run `INSERT`s: the database lives outside the program's values, and "read-only" is
about Tern values only.

All four functions can be called with method syntax: `d.exec(...)` is `db.exec(d, ...)`.

## open

```text
fn open(path: str) Db
```

Opens the SQLite database file at `path`, creating it if it doesn't exist. If it can't be
opened (for example, the directory doesn't exist), the program stops with a runtime error.

- File databases are switched to SQLite's WAL mode, which lets readers and a writer work at
  the same time. SQLite then keeps two helper files next to the database, `name-wal` and
  `name-shm`; leave them alone.
- `":memory:"` opens a temporary in-memory database. **Each thread gets its own, separate
  in-memory database** (see [Threads](#threads-and-connections) below), so use a file
  whenever `parallel` code or a web server needs to see the same data.
- Connections wait up to 5 seconds for a lock held by another connection before failing
  with "database is locked".
- A program can call `open` at most 64 times. Open each database once, at start-up, and
  pass the `Db` around.

## exec

```text
fn exec(d: Db, sql: str, params: [str]) int
```

Runs one SQL statement (`CREATE`, `INSERT`, `UPDATE`, `DELETE`, `BEGIN`, ...) and returns
the row id of the most recent successful `INSERT` on this connection. After an `INSERT`
into a table with an `INTEGER PRIMARY KEY`, that is the new row's id. For other statements
the value is left over from an earlier insert (or `0`), so ignore it.

`sql` may hold several statements separated by `;` (a schema, say), and they run in order.
With `?` parameters, write one statement per call: SQLite would bind the parameters to the
first statement only, so that is a runtime error. (`query` and `query_into` take exactly one
statement.)

```tern
import db

fn main():
    d = db.open(":memory:")
    d.exec("CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT); CREATE INDEX users_name ON users (name);", [])
    d.exec("INSERT INTO users (name) VALUES (?)", ["ada"])
    print(d.query("SELECT name FROM sqlite_master WHERE type = 'index'", []), d.query("SELECT name FROM users", []))
```

```output
[{"name": "users_name"}] [{"name": "ada"}]
```

To find out how many rows an `UPDATE` or `DELETE` changed, follow it with
`d.query("SELECT changes() AS n", [])`.

```tern
import db

fn main():
    d = db.open(":memory:")
    d.exec("CREATE TABLE users (id INTEGER PRIMARY KEY, email TEXT UNIQUE, visits INTEGER DEFAULT 0)", [])
    a = d.exec("INSERT INTO users (email) VALUES (?)", ["ada@example.com"])
    b = d.exec("INSERT INTO users (email) VALUES (?)", ["bob@example.com"])
    d.exec("UPDATE users SET visits = visits + 1 WHERE id = ?", [str(b)])
    changed = d.query("SELECT changes() AS n", [])[0]["n"]
    print(a, b, changed)
    d.exec("BEGIN", [])
    for i in 0..3:
        d.exec("INSERT INTO users (email) VALUES (?)", [f"user{i}@example.com"])
    d.exec("COMMIT", [])
    print(d.query("SELECT count(*) AS n FROM users", []))
```

```output
1 2 1
[{"n": "5"}]
```

Wrapping many inserts in `BEGIN` / `COMMIT` makes them much faster, since SQLite then
writes to disk once instead of once per statement.

## query

```text
fn query(d: Db, sql: str, params: [str]) [{str: str}]
```

Runs a `SELECT` (or any statement that returns rows) and returns every row as a map from
column name to value, as text. Numbers come back as their text (`"42"`, `"9.5"`), and
`NULL` comes back as `""`. Each map keeps the columns in the order of the `SELECT`. Use
`AS` to name computed columns; if two columns have the same name, the last one wins.

```tern
import db

fn main():
    d = db.open(":memory:")
    d.exec("CREATE TABLE items (name TEXT, price REAL, note TEXT)", [])
    d.exec("INSERT INTO items VALUES (?, ?, NULL)", ["tea", "3.5"])
    d.exec("INSERT INTO items VALUES (?, ?, ?)", ["cake", "4", "fresh"])
    rows = d.query("SELECT name, price, note FROM items ORDER BY name", [])
    print(rows)
    for r in rows:
        print(r["name"], r["price"].to_float(0.0) * 2.0, "[" + r["note"] + "]")
    stats = d.query("SELECT count(*) AS n, sum(price) AS total FROM items", [])[0]
    print(stats["n"].to_int(0), stats["total"])
    print(len(d.query("SELECT * FROM items WHERE name = ?", ["coffee"])))
```

```output
[{"name": "cake", "price": "4.0", "note": "fresh"}, {"name": "tea", "price": "3.5", "note": ""}]
cake 8.0 [fresh]
tea 7.0 []
2 7.5
0
```

`query` is the quick way to look at data. For real code, `query_into` is faster (no maps,
no string conversion) and gives you typed values.

## query_into

```text
fn query_into(d: Db, sql: str, params: [str], out: mut T) int
```

Runs a query and reads the rows straight into structs. `out` is a struct, or an array of
structs, whose fields are all `int`, `float`, `bool`, or `str`; pass it with `&`. Columns
are matched to fields **by name** (use `AS` to rename), columns with no matching field are
ignored, and a field with no matching column is left alone. `NULL` reads as `0`, `0.0`,
`false`, or `""`. Returns the number of rows the query produced.

- **Into an array** (`&todos`): the array is replaced by one element per row. Fields with
  no matching column are zero (`0`, `""`, ...).
- **Into a single struct** (`&todo`): the first row fills the matching fields and the
  other fields keep their values. With no rows, the struct is unchanged, so
  `d.query_into(sql, params, &one) > 0` means "found".

```tern
import db

struct Book:
    id: int
    title: str
    price: float
    in_stock: bool

fn main():
    d = db.open(":memory:")
    d.exec("CREATE TABLE books (id INTEGER PRIMARY KEY, title TEXT, price REAL, stock INTEGER)", [])
    d.exec("INSERT INTO books (title, price, stock) VALUES (?, ?, ?)", ["Dune", "9.99", "3"])
    d.exec("INSERT INTO books (title, price, stock) VALUES (?, ?, ?)", ["Emma", "4.5", "0"])
    books: [Book] = []
    n = d.query_into("SELECT id, title, price, stock > 0 AS in_stock FROM books", [], &books)
    print(n, books[0])
    b = Book(0, "(none)", 0.0, false)
    if d.query_into("SELECT id, title FROM books WHERE title = ?", ["Emma"], &b) > 0:
        print("found", b)
    missing = Book(0, "(none)", 0.0, false)
    print(d.query_into("SELECT * FROM books WHERE id = ?", ["99"], &missing), missing.title)
```

```output
2 Book{id: 1, title: "Dune", price: 9.99, in_stock: true}
found Book{id: 2, title: "Emma", price: 0.0, in_stock: false}
0 (none)
```

Fields of other types (arrays, maps, nested structs, enums) are a compile error; store
such data in its own table, or as JSON text in a `str` column (see [json](json.md)):

```tern error
import db

struct Post:
    id: int
    tags: [str]

fn main():
    d = db.open(":memory:")
    posts: [Post] = []
    d.query_into("SELECT id FROM posts", [], &posts)
```

```error
10: error: query_into fills a struct (or array of structs) whose fields are int, float, bool, or str; not [Post]
```

## Parameters

Every function takes the statement's parameters as a `[str]`, one string per `?` in the
SQL, in order. Parameters are always bound by SQLite, never pasted into the SQL text, so
user input can't change the statement (no SQL injection). Build the SQL from constant text
only, and pass every value as a parameter.

- Convert other values with `str(...)`: `[str(id), str(price)]`, and `"1"` / `"0"` for
  booleans.
- A string that is a plain whole number (`"42"`, `"-7"`; not `"007"` or `"4.0"`) is bound
  as an integer, other strings as text. SQLite then converts by the column's type: `"9.99"`
  stored in a `REAL` column is a number, and `"42"` stored in a `TEXT` column is text.
  Because of this, `"007"` in a `TEXT` column keeps its leading zeros.
- There is no way to pass `NULL` as a parameter; write it in the SQL (`VALUES (?, NULL)`),
  or turn empty strings into it with `NULLIF(?, '')`.
- Missing parameters are `NULL`; extra ones are ignored.

## Errors

A statement that SQLite rejects (a syntax error, a missing table, a violated `UNIQUE` or
`NOT NULL` constraint, a locked database) is a runtime error: the program prints
`runtime error: db: <SQLite's message>` to standard error and exits with status 2.

```text
runtime error: db: UNIQUE constraint failed: users.email
```

Inside a web request, the same error ends only that request, which gets a
`500 internal server error` response while the server keeps running (see
[http](http.md#errors-in-handlers)). So in a server, a constraint failure can't take the
site down, but it can't be caught and answered with a nicer message either. When you
expect a conflict, check first (`SELECT ... WHERE email = ?`), or use SQL that can't fail,
such as `INSERT OR IGNORE`, `INSERT ... ON CONFLICT DO UPDATE`, or `CREATE TABLE IF NOT EXISTS`.

## Threads and connections

A `Db` can be used from any thread: each thread lazily opens its own connection to the
database file and keeps its own cache of prepared statements (up to 64), so `parallel`
tasks and server threads run queries at the same time without locks in Tern. SQLite
itself lets many readers work at once, and one writer at a time.

Two consequences:

- Transactions (`BEGIN` ... `COMMIT`) belong to one thread's connection. Start and finish
  a transaction in the same function, not across a `parallel` block.
- `":memory:"` databases are per connection, so each thread sees its own empty database.

Inside a web request, reads share one read transaction that ends when the response is
sent, so all the reads in a request see the same data (and cost one lock instead of one
per query). A statement that writes ends that snapshot first, so writes behave exactly as
without it. Set the environment variable `TERN_DB_SNAPSHOT=0` to turn this off.

## A complete example

A JSON API for bookmarks, backed by a database file (build it with
`tern build bookmarks.tn -o bookmarks`):

```tern check
import http
import db
import json

struct Bookmark:
    id: int
    url: str
    title: str
    visits: int

struct NewBookmark:
    url: str
    title: str

fn list_all(d: db.Db) http.Response:
    marks: [Bookmark] = []
    d.query_into("SELECT id, url, title, visits FROM bookmarks ORDER BY visits DESC, id", [], &marks)
    return http.json(json.encode(marks))

fn create(d: db.Db, body: str) http.Response:
    nb = NewBookmark("", "")
    if not json.decode(body, &nb) or not nb.url.starts_with("http"):
        return http.status(400, "send {\"url\": \"https://...\", \"title\": \"...\"}")
    d.exec("INSERT INTO bookmarks (url, title) VALUES (?, ?) ON CONFLICT(url) DO NOTHING", [nb.url, nb.title])
    b = Bookmark(0, "", "", 0)
    d.query_into("SELECT id, url, title, visits FROM bookmarks WHERE url = ?", [nb.url], &b)
    return http.Response(201, "application/json", json.encode(b), {"Location": f"/bookmarks/{b.id}"})

fn visit(d: db.Db, id: str) http.Response:
    b = Bookmark(0, "", "", 0)
    if d.query_into("SELECT id, url FROM bookmarks WHERE id = ?", [id], &b) == 0:
        return http.not_found()
    d.exec("UPDATE bookmarks SET visits = visits + 1 WHERE id = ?", [id])
    return http.redirect(b.url)

fn handle(req: http.Request, d: db.Db) http.Response:
    params: {str: str} = {}
    if req.path == "/bookmarks":
        if req.method == "GET":
            return list_all(d)
        if req.method == "POST":
            return create(d, req.body)
    if req.method == "GET" and http.match(req.path, "/bookmarks/{id}", &params):
        return visit(d, params["id"])
    return http.not_found()

fn main():
    d = db.open("bookmarks.db")
    d.exec("CREATE TABLE IF NOT EXISTS bookmarks (id INTEGER PRIMARY KEY, url TEXT UNIQUE NOT NULL, title TEXT, visits INTEGER DEFAULT 0)", [])
    http.serve(8080, handle, d)
```

Try it with `curl`:

```sh
curl -X POST -d '{"url": "https://example.com", "title": "Example"}' localhost:8080/bookmarks
curl -i localhost:8080/bookmarks/1        # 302 to https://example.com, and counts a visit
curl localhost:8080/bookmarks             # [{"id":1,"url":"https://example.com","title":"Example","visits":1}]
```
