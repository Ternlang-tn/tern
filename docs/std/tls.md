# tls

The `tls` module encrypts connections with TLS 1.2 and 1.3. Importing it does three things:
`tls.connect` opens verified TLS connections as ordinary `net.Conn` values, `web.get` and
`web.fetch` accept `https://` URLs, and `web.serve_tls` serves HTTPS. It uses OpenSSL 3,
linked statically into programs that import `tls` (and only those, since it adds about 4
MB to the executable), so the program still runs on machines without OpenSSL installed.

```tern check
import tls
import web

fn main():
    res = web.get("https://example.com/")
    if web.failed(res):
        print("request failed:", res.body)      # e.g. "tls handshake: certificate verify failed: ..."
    else:
        print(res.status, len(res.body))
```

Without `import tls`, an `https://` URL fails with the message
`https:// needs \`import tls\``, and `web.serve_tls` is a runtime error saying the same.

## Clients

```text
fn connect(host: str, port: int) net.Conn
fn connect_insecure(host: str, port: int) net.Conn
fn upgrade(c: net.Conn, host: str) bool
fn version(c: net.Conn) str
fn error() str
fn trust(ca_file: str) bool
```

`tls.connect` connects, does the TLS handshake, and checks the server's certificate: it
must chain to a trusted root and name `host` (a DNS name or an IP address). Check
`c.ok()`; when it is false, `tls.error()` says why (a refused connection, a failed name
lookup, `certificate verify failed: hostname mismatch`, ...). The connection is an
ordinary `net.Conn`, so `c.read`, `c.read_line`, `c.read_exact`, `c.write` and `c.close`
encrypt and decrypt, and like every socket wait, a handshake or a read waits only in its
task.

```tern check
import net
import tls

fn main():
    c = tls.connect("example.com", 443)
    if not c.ok():
        print("can't connect:", tls.error())
        return
    print(tls.version(c))                          # "TLSv1.3"
    c.write("HEAD / HTTP/1.1\r\nHost: example.com\r\nConnection: close\r\n\r\n")
    print(c.read_line().trim())                    # "HTTP/1.1 200 OK"
    c.close()
```

`tls.upgrade` starts TLS on a connection that is already open, for protocols that begin in
plain text and switch (SMTP's STARTTLS, PostgreSQL's SSLRequest). `connect_insecure` skips
the certificate check; use it only for tests, never across a network you don't control.

Trusted roots are the system's CA bundle: `/etc/ssl/cert.pem` on macOS, and
`/etc/ssl/certs/ca-certificates.crt` (Debian, Ubuntu), `/etc/pki/tls/certs/ca-bundle.crt`
(Fedora, RHEL) and the like on Linux. The environment variables `SSL_CERT_FILE` and
`SSL_CERT_DIR` override that. `tls.trust(ca_file)` adds the CA certificates in a PEM file
for the rest of the program (a company CA, or a development CA such as mkcert's); it
returns false, with `tls.error()` saying why, if the file can't be read.

Sessions are resumed: after a first full handshake with a server, the next connection to
it uses a session ticket and skips the certificate check and the expensive key agreement.

## Servers

```text
fn web.serve_tls(r: web.Router, port: int, cert: str, key: str)
fn web.start_tls(r: web.Router, host: str, port: int, cert: str, key: str) web.Server
fn server(cert: str, key: str) Server
fn accept(c: net.Conn, s: Server) bool
```

`cert` is a PEM file with the server's certificate followed by any intermediate
certificates (Let's Encrypt's `fullchain.pem`), and `key` is its private key (`privkey.pem`).
A file that can't be loaded, or a key that doesn't match the certificate, is a runtime error
at startup. Each connection's handshake runs in the connection's task.

```tern check
import tls
import web

fn main():
    r = web.router()
    r.get("/", fn(req) web.text("hello over https"))
    web.serve_tls(r, 8443, "fullchain.pem", "privkey.pem")
```

For a TLS server that isn't HTTP, accept plain connections and call `tls.accept` in each
connection's task:

```tern check
import net
import task
import tls

fn serve_one(c: net.Conn, s: tls.Server):
    if not tls.accept(c, s):          # a client that isn't speaking TLS, or gave up
        c.close()
        return
    c.write("hello, " + c.read_line())
    c.close()

fn main():
    s = tls.server("cert.pem", "key.pem")
    l = net.listen(9443)
    while true:
        c = l.accept()
        task.spawn(fn() serve_one(c, s))
```

For development, `mkcert localhost` or
`openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -keyout key.pem -out cert.pem -days 365 -subj /CN=localhost -addext subjectAltName=DNS:localhost`
makes a certificate; clients then need `tls.trust("cert.pem")` (or `SSL_CERT_FILE`).

## Performance

One client thread, against the same Go HTTPS server on this machine (TLS 1.3, ECDSA P-256),
compared with Go's `net/http` (`GOMAXPROCS=1`) and Rust's `reqwest` + `rustls` (tokio
current-thread). The programs are in `bench/std/` (`python3 bench/std/run.py tlsclient`):

| client, 1 thread | Tern | Go | Rust |
|---|---|---|---|
| new connection per request (handshake + GET) | 2456 req/s | 1322 req/s | 2192 req/s |
| keep-alive GETs, one after another | 38427 req/s | 26957 req/s | 20171 req/s |
| 50 concurrent keep-alive clients | 109300 req/s | 69976 req/s | 63180 req/s |

Tern and Rust resume TLS sessions on new connections; Go's client doesn't by default.
