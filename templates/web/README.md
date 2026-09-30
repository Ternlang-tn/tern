# __NAME__

A web app in Tern: a JSON API with accounts (Argon2id password hashes,
JWT logins) and notes on SQLite, a page that uses it (`public/index.html`), migrations, and tests.

```sh
tern run main.tn                 # open http://localhost:8080; creates app.db and migrates it
tern test                        # the tests: validation, then every route on a real server
tern build main.tn -o __NAME__   # one binary; --target linux-static for a container
```

## The API

```sh
curl -X POST localhost:8080/api/signup -d '{"email":"ada@example.com","name":"Ada","password":"correct horse"}'
    # 201 {"id":1}      422 {"errors":{...}}      409 email taken
curl -X POST localhost:8080/api/login -d '{"email":"ada@example.com","password":"correct horse"}'
    # 200 {"token":"eyJ..."}      401 wrong password
curl localhost:8080/api/notes -H "Authorization: Bearer $TOKEN"                        # your notes
curl -X POST localhost:8080/api/notes -H "Authorization: Bearer $TOKEN" -d '{"title":"hi","body":"..."}'
curl -X PUT localhost:8080/api/notes/1 -H "Authorization: Bearer $TOKEN" -d '{"title":"hi","body":"edited"}'
curl -X DELETE localhost:8080/api/notes/1 -H "Authorization: Bearer $TOKEN"            # 204
```

## Settings (environment)

| variable | default | |
|---|---|---|
| `PORT` | 8080 | |
| `DB_PATH` | app.db | the SQLite file |
| `MIGRATIONS` | migrations | applied at startup |
| `PUBLIC_DIR` | public | static files, served at / |
| `APP_SECRET` | a development secret, with a warning | signs the JWTs: set it in production |
| `TERN_LOG_LEVEL`, `TERN_LOG_FORMAT` | info, logfmt | e.g. `warn`, `json` |

## Layout

| path | what |
|---|---|
| `main.tn` | starts the server |
| `app/` | the `app` module (every `.tn` file in it): `app.tn` settings and startup, `models.tn` request/response types and validation, `store.tn` the SQL, `handlers.tn` routes and handlers |
| `public/` | the page (plain HTML and JavaScript; no build step) and any other static files |
| `migrations/` | the schema, as numbered `.sql` files (`tern migrate --db sqlite:app.db new NAME` adds one) |
| `app_test.tn` | the tests |
| `tern.mod` | packages from outside the standard library (`tern add NAME`) |
