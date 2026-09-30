# Build a link shortener API

Build this HTTP JSON API server in **LANGUAGE**, in the current directory. Work until it is
complete, its own tests pass, and `./build.sh && ./start.sh` serves it. Don't ask questions;
where the spec is silent, choose something sensible.

## Running

- `./build.sh` builds it (installing dependencies if needed). `./start.sh` runs the built server
  in the foreground (no rebuild). Both are executable shell scripts.
- Settings from the environment: `PORT` (default 8080), `DB_PATH` (default `app.db`, a SQLite
  file, created and given its schema on startup), `APP_SECRET` (signs login tokens; a
  development default is fine).
- Storage is SQLite. Nothing else may need to be running.
- Include automated tests and a README saying how to run them.

## API

All bodies are JSON. Errors are `{"error": "message"}` unless said otherwise.

| Request | Answers |
|---|---|
| `GET /healthz` | 200, body `ok` |
| `POST /api/signup` `{"email", "password"}` | 201 `{"id": <int>}`. 422 `{"errors": {"<field>": "<message>", ...}}` if the email has no `@` or its domain has no `.`, or the password is shorter than 8 characters (every failing field listed). 409 if the email is taken (emails compare case-insensitively). |
| `POST /api/login` `{"email", "password"}` | 200 `{"token": "<string>"}`; 401 if the email or password is wrong. |
| `POST /api/links` `{"url", "slug"?}` | 201 `{"slug", "url", "clicks": 0}`. `url` must start with `http://` or `https://`. `slug` is optional: 3 to 32 characters of `a-z`, `0-9`, `-`; when absent, generate a random 7-character one of `a-z0-9`. 422 (as for signup) on a bad url or slug; 409 if the slug is taken. |
| `GET /api/links` | 200: the caller's links, newest first: `[{"slug", "url", "clicks"}, ...]` |
| `GET /api/links/{slug}` | 200 `{"slug", "url", "clicks"}`; 404 if there's no such link or it isn't the caller's. |
| `DELETE /api/links/{slug}` | 204; 404 if there's no such link or it isn't the caller's. |
| `GET /{slug}` | 302 with `Location: <url>`, and the link's click count goes up by one; 404 if there's no such link. This is the hot path: make it fast, and the counts must be exact under concurrent requests. |

- `/api/links` routes need `Authorization: Bearer <token>` from login: 401 without a valid one.
- Store passwords only as a slow salted hash (bcrypt, scrypt, or Argon2).
- A malformed JSON body is a 400.
