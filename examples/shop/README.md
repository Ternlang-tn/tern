# shop: a JSON API in Tern

A small but complete web service: accounts with Argon2id password hashes and JWT logins, a
product catalog in PostgreSQL cached in Redis, orders placed in a database transaction,
login rate limiting shared through Redis, input validation with 422 answers, Prometheus
metrics, static files, structured logs, and graceful shutdown. It's about 300 lines of Tern
(`main.tn` and the `api/` package), and the same service is written in Rust and Go in
`bench/shop/` for the comparison in `bench/shop/results.md`.

## Running it

It needs PostgreSQL and Redis. With both running locally:

```
cd examples/shop
SHOP_DB=postgres://user:pass@localhost:5432/shop SHOP_REDIS=redis://localhost:6379/0 \
SHOP_SECRET=$(openssl rand -hex 32) tern run main.tn
```

The first start creates the tables and seeds 1000 products. Settings (environment):

| variable | default | |
|---|---|---|
| `SHOP_PORT` | 8080 | |
| `SHOP_DB` | postgres://postgres:tern@127.0.0.1:55432/postgres | PostgreSQL URL |
| `SHOP_DB_POOL` | 16 | database connections |
| `SHOP_REDIS` | redis://127.0.0.1:56379/3 | Redis URL |
| `SHOP_SECRET` | (a development secret, with a warning) | signs the JWTs |
| `SHOP_PUBLIC` | public | static files |
| `TERN_ASYNC_THREADS` | one per core | worker threads |
| `TERN_LOG_LEVEL`, `TERN_LOG_FORMAT` | info, logfmt | e.g. `warn`, `json` |

## The API

```
curl -X POST localhost:8080/api/signup -d '{"email":"ada@example.com","name":"Ada","password":"correct horse"}'
    201 {"id":1}            422 {"errors":{...}}         409 email taken
curl -X POST localhost:8080/api/login -d '{"email":"ada@example.com","password":"correct horse"}'
    200 {"token":"eyJ..."}  401 wrong password           429 more than 10 tries a minute
curl localhost:8080/api/products?page=2          # 20 per page, cached 10 s
curl localhost:8080/api/products/7               # cached 30 s; 404 if there's none
curl -X POST localhost:8080/api/orders -H "Authorization: Bearer $TOKEN" -d '{"product_id":7,"qty":2}'
    201 {"id":..,"product_id":7,"qty":2,"total_cents":..,"created_at":".."}   409 out of stock
curl localhost:8080/api/orders -H "Authorization: Bearer $TOKEN"   # your last 20 orders
curl localhost:8080/metrics                      # Prometheus
```

## Layout

| file | what |
|---|---|
| `main.tn` | reads the settings, connects, serves until SIGINT / SIGTERM, then closes |
| `api/app.tn` | settings, the connections, the schema and seed data |
| `api/models.tn` | request and response types, validation rules |
| `api/handlers.tn` | the handlers, the Redis login limiter, the access log, the routes |
| `api_test.tn` | `tern test examples/shop`: validation, and the whole flow when the databases are up |
| `public/` | static files |

How it uses the libraries: `pg.pool` for the database (orders use `db.begin()` / `commit()`,
which bind the connection to the handler's task); `redis` for caching (`set_ex`) and the
login limiter (a pipelined `INCR` + `EXPIRE NX`); `crypto.hash_password` / `verify_password`;
`auth.jwt_for` and `auth.require_jwt` for tokens; `roost.check()` for validation;
`r.metrics`, `r.files`, and `r.wrap(access_log)` with `log.info_with` for the rest.

## Load test

`bench/shop/load/load.go` signs up users, logs them in, then runs a mixed workload
(product lookups, catalog pages, orders, order history, logins) against any of the three
implementations; `bench/shop/run.tn` builds them all and compares throughput, latency
percentiles, memory and binary size.
