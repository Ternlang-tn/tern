# web

The `web` module is an axum-style web framework on Tern's tasks: a router with path
parameters, middleware, WebSockets, server-sent events, an HTTP client, and (covered on this
page) static files, file uploads, streamed request bodies, HTTPS, connection limits and
graceful shutdown. Every function is listed at the top of `library/web/web.tn`; the
[reference](../reference.md) has the one-line summary.

```tern check
import web

fn main():
    r = web.router()
    r.get("/hello/{name}", fn(req) web.text("hello " + req.param("name")))
    r.files("/", "./public")                  # everything else: files from ./public
    web.serve(r, 8080)
```

## Static files

```text
fn files(r: mut Router, prefix: str, dir: str)
fn file_response(path: str, req: Request) Response
```

`r.files("/assets", "./public")` answers `GET /assets/css/app.css` with `./public/css/app.css`
(and `GET /assets/` with `./public/index.html`). It sets `Content-Type` from the file
extension, sends `ETag` and `Last-Modified` and answers `304 Not Modified` to a client that
already has the file, serves single byte ranges (`206`, for video seeking and resumed
downloads), and streams big files from disk instead of reading them into memory. Paths
containing `..`, and dot files other than `.well-known`, are `404`, so a request can't
reach outside `dir` or read `.env`. `web.file_response(path, req)` sends one file from a
handler, with the same headers; `path` is relative to the working directory (or absolute),
and a path with `..` is refused the same way. `r.files("/", dir)` serves a whole site,
including `/` itself (from `dir/index.html`).

## File uploads

```text
fn parts(req: Request) [Part]
fn part(req: Request, name: str) Part
```

An HTML form with `enctype="multipart/form-data"` (any form with a file input) sends its
fields as parts. `req.parts()` returns them all; `Part` has `name` (the form field),
`filename` (`""` for a plain field), `content_type` and `data`. These read the request's
buffered body, which is limited to `TERN_WEB_MAX_BODY_MB` (16 MB by default).

```tern check
import fs
import web

fn upload(req: web.Request) web.Response:
    f = req.part("photo")
    if f.filename == "":
        return web.status(400, "no file")
    fs.write("uploads/" + f.filename.replace("/", "_"), f.data)
    return web.text(f"saved {len(f.data)} bytes")

fn main():
    r = web.router()
    r.post("/upload", upload)
    web.serve(r, 8080)
```

## Streamed request bodies

```text
fn post_stream(r: mut Router, path: str, h: fn(Request) Response)
fn put_stream(r: mut Router, path: str, h: fn(Request) Response)
fn read_body(req: Request, max: int) str          the next piece ("" at the end)
fn save_body(req: Request, path: str) int         the rest into a file: bytes, or -1
fn next_part(req: Request, p: mut Part) bool      multipart: the next part (its data is "")
fn read_part(req: Request, max: int) str
fn save_part(req: Request, path: str) int
```

For uploads of any size in constant memory, register the route with `post_stream` (or
`put_stream`). Its handler runs as soon as the request's headers arrive, with `req.body`
empty, and reads the body itself, a piece at a time; `Content-Length` and chunked bodies
both work, and the size limit doesn't apply. Whatever the handler doesn't read is skipped
before the next request on the connection. Read the body in the handler's own task (not in
a task it spawns).

```tern check
import web

fn upload(req: web.Request) web.Response:
    saved = ""
    p = web.Part("", "", "", "")
    while req.next_part(&p):
        if p.filename != "":
            n = req.save_part("/tmp/upload-" + p.name)
            saved += f"{p.filename}: {n} bytes\n"
    return web.text(saved)

fn main():
    r = web.router()
    r.post_stream("/upload", upload)
    web.serve(r, 8080)
```

## Validating input

```text
fn check() Check
fn required(v: mut Check, field: str, value: str)
fn min_len(v: mut Check, field: str, value: str, n: int)        fn max_len(...)
fn between(v: mut Check, field: str, value: int, lo: int, hi: int)
fn one_of(v: mut Check, field: str, value: str, options: [str])
fn email(v: mut Check, field: str, value: str)
fn fail(v: mut Check, field: str, message: str)
fn valid(v: Check) bool
fn problems(v: Check) Response
```

A `Check` collects every problem with a request (each field keeps its first), so the client
learns about all of them at once; `v.problems()` answers `422` with
`{"errors": {"name": "is required", "age": "must be between 13 and 120"}}`.

```tern check
import web

struct Signup:
    name: str
    email: str
    age: int

fn signup(req: web.Request) web.Response:
    s = Signup("", "", 0)
    if not req.json(&s):
        return web.status(400, "expected JSON")
    v = web.check()
    v.required("name", s.name)
    v.max_len("name", s.name, 100)
    v.email("email", s.email)
    v.between("age", s.age, 13, 120)
    if not v.valid():
        return v.problems()
    return web.text("welcome, " + s.name)

fn main():
    r = web.router()
    r.post("/signup", signup)
    web.serve(r, 8080)
```

## Rate limiting and client addresses

```text
fn rate_limit(per_second: float, burst: int) middleware
fn rate_limit_by(per_second: float, burst: int, key: fn(Request) str) middleware
fn peer(req: Request) str               "1.2.3.4:5678"
fn client_ip(req: Request) str
fn trust_proxies(n: int)
```

`web.rate_limit(5.0, 20)` gives each client IP a token bucket that holds 20 requests and
refills at 5 a second; past it, requests get `429 Too Many Requests` with `Retry-After`.
`rate_limit_by` buckets by your own key instead (an API key header, a user id). Buckets are
shared by all threads and idle ones are forgotten.

`req.client_ip()` is the connection's address. Behind a load balancer or reverse proxy, call
`web.trust_proxies(n)` with the number of proxies in front of the server: `client_ip` then
takes the `X-Forwarded-For` entry those proxies added, counting n from the right. The
entries further left were sent by the client and can't be trusted.

## Metrics

```text
fn metrics(r: mut Router, path: str)
fn metric_add(name: str, labels: str, value: float)     a counter
fn metric_set(name: str, labels: str, value: float)     a gauge
```

`r.metrics("/metrics")` serves Prometheus' text format: `tern_http_requests_total` and a
`tern_http_request_duration_seconds` histogram by route pattern, method and status,
`tern_http_connections`, and the process's CPU seconds, peak memory and uptime, plus
whatever the program records with `web.metric_add("jobs_total", "queue=\"email\"", 1.0)`
and `web.metric_set("queue_depth", "", 42.0)`. Counting starts when a router asks for
metrics, and costs a timer read and a short lock per request.

## HTTPS

```text
fn serve_tls(r: Router, port: int, cert: str, key: str)
fn start_tls(r: Router, host: str, port: int, cert: str, key: str) Server
```

With `import tls`, a server can speak HTTPS: `cert` is the PEM certificate chain and `key`
its private key. See [tls](tls.md), which also covers `https://` URLs in `web.get`.

## Connection limits and shutdown

```text
fn max_connections(r: mut Router, n: int)
```

`r.max_connections(n)` (or `TERN_WEB_MAX_CONNS=n`) caps the connections open at once;
at the cap the server stops accepting until one closes, and new clients wait in the
kernel's queue instead of being refused.

`web.serve` shuts down gracefully on SIGINT (Ctrl-C) and SIGTERM (what `kill`, systemd and
container runtimes send): it stops accepting, closes idle keep-alive connections, lets the
requests in progress finish for up to `TERN_WEB_DRAIN_SEC` seconds (default 10; a second
signal cuts it short), then returns, so code after `web.serve` runs and the program exits 0.

```text
$ ./app
tern: serving http://localhost:8080 on 14 threads
^Ctern: SIGINT: shutting down (finishing 3 connections, up to 10s)
```
