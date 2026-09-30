# http

The `http` module runs web servers. `http.serve` starts an HTTP/1.1 server that uses every
core, and calls your handler function for each request; the rest of the module is small
helpers for building responses and reading requests. This page covers the `Request` and
`Response` types, the three ways to share state with handlers, every helper function, the
server's limits, and what happens when a handler fails.

```tern check
import http

fn handle(req: http.Request) http.Response:
    if req.path == "/":
        return http.text("hello from tern")
    return http.not_found()

fn main():
    http.serve(8080, handle)
```

Build and run it, then visit `http://localhost:8080/`:

```sh
tern build hello.tn -o hello && ./hello
# tern: serving http://localhost:8080 on 14 threads
```

There is no HTTP client in the module; it is for serving only. The whole app compiles to
one small binary with no dependencies beyond the C library (and SQLite, if you
`import sqlite`).

## Request

```text
struct Request:
    method: str                 # "GET", "POST", ...
    path: str                   # "/users/42"
    query: str                  # "page=2&sort=name" (raw; see query_param)
    headers: {str: str}         # names as sent by the client
    body: str
```

- `path` is the part of the URL before `?`, exactly as the client sent it: it is **not**
  URL-decoded (`/a%20b` stays `/a%20b`). `http.match` decodes the parts it captures.
- `query` is the part after `?`, also raw, or `""` if there is none. Read values with
  `query_param`.
- `headers` keys keep the client's spelling (`Content-Type` or `content-type`). Look them
  up with `header`, which ignores case. At most 64 headers are kept per request.
- `body` is the request body (for example, a JSON document or a form), as bytes.

## Response

```text
struct Response:
    status: int
    content_type: str
    body: str
    headers: {str: str}
```

The server writes the status line, a `Content-Type` header from `content_type` (left out if
it is `""`), every entry of `headers` as it is, a `Content-Length`, and the body. The
helpers below cover the common cases; build a `Response` yourself for anything else:

```tern
import http

fn main():
    csv = http.Response(200, "text/csv", "id,name\n1,ada\n", {"Cache-Control": "no-store"})
    created = http.Response(201, "application/json", `{"id":7}`, {"Location": "/items/7"})
    empty = http.Response(204, "", "", {})
    print(csv.status, created.headers["Location"], empty.content_type == "")
```

```output
200 /items/7 true
```

## serve

```text
fn serve(port: int, handler)                 # handler: fn(req: http.Request) http.Response
fn serve(port: int, handler, app)            # handler: fn(req: http.Request, app: App) http.Response
fn serve(port: int, handler, &app)           # handler: fn(req: http.Request, app: mut App) http.Response
```

Listens on `port` on every network interface (IPv4) and answers requests forever; `serve` never
returns. The handler must be a top-level function (not a lambda) of the shape shown. The
compiler generates the glue between the server and your handler, which is why `serve` has
three forms instead of a single signature.

It prints `tern: serving http://localhost:PORT on N threads` to standard error. If the port
can't be used (for example, another program has it), it prints `tern: bind: Address already
in use` and the program exits with status 1.

### Sharing state with handlers

The third argument chooses how handlers see your app's data:

| Form | The handler gets | Requests run |
|---|---|---|
| `serve(port, handle)` | nothing but the request | fully in parallel |
| `serve(port, handle, app)` | `app: App`, read-only, shared by all threads | fully in parallel |
| `serve(port, handle, &app)` | `app: mut App`, which it may change | one at a time |

The read-only form is for data loaded once at start-up (configuration, lookup tables, a
`sqlite.Db`). The `mut` form lets handlers change shared state safely: the server runs such
requests one at a time, so two requests can never race on `app`. Keep those handlers
short; for heavy traffic, keep changing data in the database instead.

The compiler checks that the form matches the handler:

```tern error
import http

struct Counter:
    hits: int

fn handle(req: http.Request, c: mut Counter) http.Response:
    c.hits += 1
    return http.text(f"visit number {c.hits}")

fn main():
    c = Counter(0)
    http.serve(8080, handle, c)
```

```error
12: error: `handle` changes the app state, so pass it with `&`; requests then run one at a time
```

With `http.serve(8080, handle, &c)` it compiles, and every visitor gets a unique number.

### Threads

The server runs an event loop (kqueue on macOS, epoll on Linux and Android) on one thread
per core, with keep-alive connections and pipelining. Set `TERN_HTTP_THREADS` to choose the
number of threads. A handler may itself use `parallel` blocks.

### Limits and timeouts

| Limit | Default | What happens | Change with |
|---|---|---|---|
| Request body size | 16 MB | `413 Payload Too Large`, connection closed | `TERN_HTTP_MAX_BODY_MB` |
| Request line and headers | 64 KB | `400 Bad Request`, connection closed | |
| Headers per request | 64 | extra headers are dropped | |
| Idle keep-alive connection | 60 s | connection closed | `TERN_HTTP_IDLE_SEC` |
| Slow client (a request started but not finished) | 10 s | connection closed | `TERN_HTTP_HEADER_SEC` |

Malformed requests get `400 Bad Request`. The environment variables are read when `serve`
starts, e.g. `TERN_HTTP_MAX_BODY_MB=64 ./app`.

Not supported: TLS (put a proxy such as Caddy or nginx in front, or use [roost](roost.md) with
[tls](tls.md)), HTTP/2,
request bodies sent with chunked transfer encoding (the body must have a
`Content-Length`), and streaming responses (the whole body is built, then sent).

### Errors in handlers

A runtime error inside a handler (an index out of range, a missing map key, a division by
zero, a failed SQL statement) doesn't stop the server. That request is answered with
`500 internal server error`, a line is logged to standard error, and the server carries on:

```text
tern: GET /crash failed: runtime error in handle (hello.tn:6): index 5 out of bounds (length 1)
```

With `serve(port, handle, &app)`, changes a failing handler made to `app` before the error
are kept, so update `app` at the end of the handler, after the checks that can fail.

`serve` is not available on WebAssembly (a compile error). The other functions on this
page work everywhere, so request-handling code can be tested anywhere.

## text

```text
fn text(body: str) Response
```

A `200` response with content type `text/plain; charset=utf-8`.

## html

```text
fn html(body: str) Response
```

A `200` response with content type `text/html; charset=utf-8`. The body is sent as is;
escape user input yourself (at least `&`, `<`, `>`, and `"`) before putting it in HTML.

## json

```text
fn json(body: str) Response
```

A `200` response with content type `application/json`. `body` must already be JSON text,
usually from `json.encode` (see [json](json.md)): `http.json(json.encode(users))`. Note that
with `import http` and `import json` both, `http.json(...)` builds a response and
`json.encode(...)` makes the text.

## status

```text
fn status(code: int, body: str) Response
```

A response with any status code and a plain-text body: `http.status(400, "missing name")`.
For JSON errors, set the fields yourself:
`http.Response(400, "application/json", body, {})`, or change `status` on a response:
`r = http.json(body)` then `r.status = 422`.

## not_found

```text
fn not_found() Response
```

A `404` response with the body `not found`.

## redirect

```text
fn redirect(to: str) Response
```

A `302 Found` response with a `Location: to` header and an empty body. For a permanent
redirect, change the status: `r = http.redirect(url)` then `r.status = 301`.

```tern
import http

fn main():
    print(http.text("hi"))
    print(http.json("[1,2]").content_type, http.html("<p>").content_type)
    print(http.status(422, "bad email"))
    print(http.not_found().status, http.redirect("/login").headers)
    r = http.redirect("https://example.com/")
    r.status = 301
    print(r.status, r.body == "")
```

```output
http.Response{status: 200, content_type: "text/plain; charset=utf-8", body: "hi", headers: {}}
application/json text/html; charset=utf-8
http.Response{status: 422, content_type: "text/plain; charset=utf-8", body: "bad email", headers: {}}
404 {"Location": "/login"}
301 true
```

## query_param

```text
fn query_param(req: Request, name: str) str
```

The value of `name` in the request's query string, URL-decoded (`+` and `%20` become
spaces), or `""` if it isn't there. If the name appears more than once, the first one
wins. A name with no `=` (as in `?debug`) isn't found; test for it with
`req.query.contains("debug")`. To read a numeric parameter, combine it with `to_int`:
`http.query_param(req, "page").to_int(1)`.

The same function reads `application/x-www-form-urlencoded` form bodies: make a `Request`
whose `query` is the body, as in the example at the end.

## header

```text
fn header(req: Request, name: str) str
```

The value of the header `name`, ignoring case, or `""` if the request doesn't have it.

```tern
import http

fn main():
    req = http.Request("GET", "/search", "q=tern+lang&page=2&tag=a%26b&debug", {"User-Agent": "curl/8.0", "X-Api-Key": "k1"}, "")
    print(http.query_param(req, "q"), http.query_param(req, "page").to_int(1), http.query_param(req, "tag"))
    print("[" + http.query_param(req, "debug") + "]", req.query.contains("debug"), "[" + http.query_param(req, "sort") + "]")
    print(http.header(req, "user-agent"), http.header(req, "X-API-KEY"), "[" + http.header(req, "Cookie") + "]")
```

```output
tern lang 2 a&b
[] true []
curl/8.0 k1 []
```

## match

```text
fn match(path: str, pattern: str, params: mut {str: str}) bool
```

Matches a path against a pattern such as `"/users/{id}/posts/{post}"`, where each `{name}`
matches one whole path segment. On a match, it returns `true` and **replaces** `params` with
the captured values (URL-decoded), keyed by name. If it doesn't match, it returns `false`
and leaves `params` unchanged.

The path and the pattern must have the same number of `/`-separated segments, so
`/users/42/` (with a trailing slash) doesn't match `/users/{id}`. A segment can be empty:
`/users/` matches `/users/{id}` with `id` equal to `""`, so check captured values before
using them. Captured values are always strings; convert them with `to_int`.

```tern
import http

fn main():
    p: {str: str} = {}
    print(http.match("/users/42/posts/7", "/users/{id}/posts/{post}", &p), p)
    print(http.match("/files/my%20notes.txt", "/files/{name}", &p), p)
    print(http.match("/users/42/", "/users/{id}", &p), p)
    print(http.match("/users/", "/users/{id}", &p), p)
    print(http.match("/about", "/about", &p), p)
    id = 0
    if http.match("/orders/1001", "/orders/{id}", &p):
        id = p["id"].to_int(-1)
    print(id)
```

```output
true {"id": "42", "post": "7"}
true {"name": "my notes.txt"}
false {"name": "my notes.txt"}
true {"id": ""}
true {}
1001
```

`match` is a soft keyword in Tern, which is why a function can be called `match`.

## A complete example

A guestbook: an HTML form, a form-encoded `POST`, a JSON API, and state shared between
requests with `mut`:

```tern check
import http
import json

struct Entry:
    name: str
    message: str

struct Book:
    entries: [Entry]

fn escape(s: str) str:
    return s.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;").replace(`"`, "&quot;")

fn page(b: Book) http.Response:
    out = `<h1>Guestbook</h1><form method="post" action="/sign">`
    out += `<input name="name"> <input name="message"> <button>Sign</button></form><ul>`
    for e in b.entries:
        out += "<li><b>" + escape(e.name) + "</b>: " + escape(e.message) + "</li>"
    return http.html(out + "</ul>")

fn sign(req: http.Request, b: mut Book) http.Response:
    form = http.Request("", "", req.body, {}, "")          # read the form body like a query string
    name = http.query_param(form, "name").trim()
    message = http.query_param(form, "message").trim()
    if name == "" or message == "" or len(message) > 500:
        return http.status(400, "name and message (up to 500 bytes) are required")
    b.entries.push(Entry(name, message))
    return http.redirect("/")

fn handle(req: http.Request, b: mut Book) http.Response:
    params: {str: str} = {}
    if req.method == "GET" and req.path == "/":
        return page(b)
    if req.method == "POST" and req.path == "/sign":
        return sign(req, &b)
    if req.method == "GET" and req.path == "/api/entries":
        return http.json(json.encode(b.entries))
    if req.method == "GET" and http.match(req.path, "/api/entries/{n}", &params):
        n = params["n"].to_int(-1)
        if n < 0 or n >= len(b.entries):
            return http.status(404, f"no entry {params["n"]}")
        return http.json(json.encode(b.entries[n]))
    return http.not_found()

fn main():
    book = Book([Entry("tern", "first!")])
    http.serve(8080, handle, &book)
```

```sh
curl -d 'name=Ada&message=Hello+there' localhost:8080/sign     # 302 back to /
curl localhost:8080/api/entries          # [{"name":"tern","message":"first!"},{"name":"Ada","message":"Hello there"}]
curl localhost:8080/api/entries/5        # 404: no entry 5
```

For a database-backed server, see the example at the end of [sqlite](sqlite.md#a-complete-example).
