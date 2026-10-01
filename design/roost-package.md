# roost as a package

Decided (2026-09-29): roost, the web framework, stops being built in. Like Rust's axum on top
of hyper, the engine goes into the standard library's `http`, and roost becomes a pure-Tern
package in its own repository, added with `tern add roost` and versioned on its own. This
happens before launch, because package boundaries are hard to move once people depend on them.

```text
$ tern add roost          # tern.mod: roost = github.com/Ternlang-tn/roost@v0.1.0

import roost

fn show(req: roost.Request) roost.Response:      # type aliases of http.Request / http.Response
    return roost.text("hi")

fn main():
    r = roost.router()
    r.get("/", show)
    roost.serve(r, 8080)
```

## Why it can't just move today

A package can't carry roost's engine. The compiler registers 73 private C functions for it
(`roost._server_new`, `roost._header`, ...: 225 entries in `compiler/checker/tables.tn`),
generates glue that calls handler closures from the C server (`web_glue` in
`compiler/codegen/cgen.tn`), and the server itself (`runtime/web.h`, 2,900 lines) sits inside
the task scheduler: per-core kqueue/epoll, the route trie, WebSocket framing, task pinning.
Tern's `extern` can't express any of that (no structs with strings, no C calling closures that
take a Request, no scheduler internals). The Tern part of roost is ~940 lines.

## Stages

1. **Type aliases** (language). **Done 2026-09-29**: resolver-only (`qualify` maps an alias to its
   target), so codegen output is unchanged; tests/run/lang_type_alias, tests/reject/type_alias_*. `type Request = http.Request` at the top level of a module:
   the alias and its target are the same type (fields, functions found through `x.f()`,
   equality), and `roost.Request(...)` constructs one. Grammar, reference, a run test, a reject
   test (an alias of an unknown type, alias cycles), `tern x llms`.
2. **The engine into stdlib `http`**. **Done 2026-10-01** (with stage 3): every `roost._*` builtin is
   `http.*`; request-text lookups are in `runtime/http_text.h` so reading a request doesn't pull
   in the engine. `http.serve` stays on its own small server rather than the engine (hello
   71,288 to 70,728 bytes, no web.h, no task runtime). Breaking: the old `http` Request/Response
   fields changed and `http.query_param` is gone (`req.query(name)`). Request, Response, Socket, Stream, Part, Server,
   ClientRequest, the C-backed functions (serve/start/stop, route registration, headers, body
   streaming, WebSockets, SSE, the HTTP client), and the glue move from roost to `http`:
   `tables.tn` entries become `http._*`, `web_glue` keys on `http.Request`. The old `http`
   server (`runtime/http.h`: `http.serve(port, handler[, app])`, its own Request/Response) is
   folded in: `http.serve(port, handler)` stays as the one-line server, on the engine. Check
   bench/web and bench/web2 before and after (the old server's numbers are on the home page).
3. **roost on top of `http`**. **Done 2026-10-01**: `type Request = http.Request` and so on,
   forwarders keep the public API; auth and sentry import only `http`. Still in `library/roost/` so everything keeps building: the
   router DSL, middleware, extractors, validation, the client helpers, and aliases for the
   engine types. No `_` builtins left in roost.
4. **Out of the tree**. Decided 2026-10-01: done at launch, as its first step, together with making
   Tern public (the Ternlang-tn org exists with no repos; a public framework for an unreleased
   language helps no one, and a private repo now would be a second copy to keep in sync).
   Done already so the move is mechanical: the compiler has no roost special case (the
   `r.get` -> `roost.route_get` alias is gone: Router.get/post/put/delete/patch are plain
   functions), and roost has no HTTP client of its own (http.get / http.fetch, as axum leaves
   the client to reqwest). Leaving with it: sentry (a vendor SDK, http-only) and openapi
   (built on roost's router), each its own repo and index entry. auth stays: generic JWT and
   cookies over http. Original plan: `Ternlang-tn/roost` with its tern.mod, tests (the web_* and std_web_*
   run tests that test roost rather than the engine move with it) and README; an index entry
   so `tern add roost` finds it; templates/web and examples get `roost` in their tern.mod;
   `library/roost/` goes away (with `import roost` without the package giving an error that
   says `tern add roost`). auth, sentry and openapi keep depending on `http` only, or become
   packages that depend on roost.
5. **Docs and site**: roost's docs move to its repository and a page on ternlang.dev; the
   standard library pages cover `http`.

strata (~/tern/strata) imports web/roost in ~40 files: its owner switches it (add roost to its
tern.mod) after stage 4. (The `import web` alias was removed 2026-09-30.)
