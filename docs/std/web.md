# web

The `web` module is an axum-style web framework on Tern's tasks: a router with path
parameters, middleware, WebSockets, server-sent events, an HTTP client, and (covered on this
page) static files, file uploads, streamed request bodies, HTTPS, connection limits and
graceful shutdown. Every function is listed at the top of `std/web.tn`; the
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
handler, with the same headers.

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
