# auth

The `auth` package signs and checks JSON Web Tokens (HS256) and keeps sessions in signed
cookies, with a middleware that guards web routes. It's a package of its own (`import auth`)
so web programs that don't need it don't carry the crypto code. For password hashing use
[crypto](crypto.md)'s `hash_password` and `verify_password`.

```tern
import auth

fn main():
    secret = "change me: 32 random bytes, kept outside the code"
    token = auth.jwt_for("user-7", secret, 3600)
    t = auth.jwt_verify(token, secret)
    print(t.ok, t.subject)
    print(auth.jwt_verify(token, "wrong secret").error)
```

```output
true user-7
bad signature
```

## JSON Web Tokens

```text
fn jwt_encode(payload_json: str, secret: str) str
fn jwt_for(subject: str, secret: str, ttl_seconds: int) str
fn jwt_verify(token: str, secret: str) Token
fn require_jwt(secret: str) fn(web.Request, fn(web.Request) web.Response) web.Response
```

`jwt_for` makes a token whose payload is `{"sub": subject, "iat": now, "exp": now + ttl}`;
`jwt_encode` signs any JSON object you give it. `jwt_verify` returns a `Token` with `ok`,
`payload` (the JSON: `json.decode` it into your own struct for custom claims), `subject`
(the `sub` claim) and `error` (`"bad signature"`, `"expired"`, `"not valid yet"`,
`"unsupported algorithm (only HS256)"`, `"malformed token"`). The signature is compared in
constant time, and a token claiming any algorithm other than HS256 (including `none`) is
rejected. Tokens interoperate with other JWT libraries.

`auth.require_jwt(secret)` is middleware: requests without a valid
`Authorization: Bearer <token>` get 401 with `WWW-Authenticate: Bearer`; the others reach the
handler with `req.ctx_value("jwt.sub")` (the subject) and `req.ctx_value("jwt")` (the payload).

```tern check
import auth
import web

fn profile(req: web.Request) web.Response:
    return web.text("hello " + req.ctx_value("jwt.sub"))

fn main():
    secret = "..."
    api = web.router()
    api.get("/profile", profile)
    api.layer(auth.require_jwt(secret))
    r = web.router()
    r.nest("/api", api)
    web.serve(r, 8080)
```

## Sessions

```text
fn session(req: web.Request, secret: str) {str: str}
fn set_session(res: mut web.Response, secret: str, data: {str: str})
fn set_session_for(res: mut web.Response, secret: str, data: {str: str}, max_age_seconds: int, attrs: str)
fn clear_session(res: mut web.Response)
```

The session lives in a cookie named `session`: the data as JSON, base64url-encoded and
signed with HMAC-SHA256, set `HttpOnly; SameSite=Lax` for 30 days (`set_session_for` picks
the lifetime and adds attributes, such as `Secure` behind HTTPS). `session` returns `{}` if
there is no cookie, or it was changed, or it has expired. The user can read the data but not
change it, so store ids and flags, not secrets, and keep it small (browsers keep about 4 KB
per cookie). There's no server-side store, so ending a session means clearing the cookie.

```tern check
import auth
import web

fn login(req: web.Request) web.Response:
    res = web.redirect("/")
    auth.set_session(&res, "secret", {"user": req.form("user")})
    return res

fn home(req: web.Request) web.Response:
    s = auth.session(req, "secret")
    if "user" in s:
        return web.text("hello " + s["user"])
    return web.redirect("/login")

fn main():
    r = web.router()
    r.post("/login", login)
    r.get("/", home)
    web.serve(r, 8080)
```
