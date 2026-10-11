# Moving pg, sqlite, redis, migrate and sqlgen out of library/

Status: steps 1, 2, 4 and 5 done (2026-10-11: migrate, sqlgen and pg are Ternlang-tn/NAME; std
`sql` decodes rows for every driver; redis is pure Tern in library/ (77d2c33), its repo move
still to do). Step 3 (sqlite, pure Tern + `os.at_exit`) is ported onto 77d2c33 and passes the
suites but is not landed: exec_later retry fix, benchmarks vs C and the repo move remain;
state, patch and next steps in ~/tern/wip/packages-out-of-library/. Decided with the user: only the standard library
is built in. These five are packages, and like roost, auth, grpc, queue, openapi and sentry
(moved 2026-10-05, commit 00def0a) they belong in their own repositories, added with
`tern add NAME`. Today they still ship inside an install (library/NAME/) because the compiler
and runtime are tied to them; the site and docs already call them packages that "come with
Tern for now".

## The rule

**Packages are 100% Tern.** The one exception is a package whose product *is* a C library
(SQLite): it binds the system library with a thin `extern` block and does everything else in
Tern. The runtime keeps no package-specific C, and the compiler knows no package by name.

This is Go's shape: `database/sql` (the generic part) is in the standard library; the drivers
(pgx, go-redis: pure Go; go-sqlite3: a cgo binding) and tools (sqlc, migrate) are third party.

## How tied each one is today

| Package | Coupling | Effort |
|---|---|---|
| migrate (583 lines), sqlgen (981) | None in the language: plain Tern over pg and sqlite. Only `tern migrate` / `tern sqlgen` (compiler/main.tn dispatches to tools/migrate.tn, tools/sqlgen.tn, which import them). | small |
| redis (420) | Builtins the checker knows by qualified name (`redis._call`, `_call1`, `_mux_*`, `_worker`, `_tls`, `_crlf`, `error`: compiler/checker/tables.tn); the connection multiplexing is C in runtime/base.h, async.h, net.h. | medium |
| sqlite (94 + runtime) | `sqlite.*` builtins in tables.tn; codegen emits SQLite C for `query` and a per-struct decoder for `query_into` (compiler/codegen/cgen_glue.tn ~378-465, cgen.tn ~2864-2920); `-lsqlite3` linked when `sqlite.*` is used (compiler/targets/targets.tn target_libs, the `sqlite` target feature); runtime/db.h (383), db_writer.h (158: per-thread write batches / group commit, wired into the scheduler), db_later.h (165: exec_later write-behind thread). | large |
| pg (1134 + runtime) | `pg._decode_rows` / `pg._decode_error`: codegen generates a per-struct decoder straight from DataRow bytes (cgen.tn ~2921; the speed behind StackGrep and SkimmerDB); runtime/pg.h (191). | large |

## Plan, in order

1. **Done.** **migrate and sqlgen** to Ternlang-tn/migrate and Ternlang-tn/sqlgen (private, v0.1.0).
   They keep importing pg and sqlite from library/ until those move. Follow the roost checklist
   below. `tern migrate` / `tern sqlgen`: either keep them as thin launchers that run the
   package's code (needs the install to carry the root `tern.mod` + `deps/`, or resolve from
   `bundled/`), or drop them for a per-package main (`tern run deps/migrate/cmd/main.tn`), the
   way sqlc and migrate are separate tools in Go. Leaning: keep the commands as launchers
   (templates and docs use them). Done that way: an install carries the root `tern.mod`,
   `tern.lock` and `deps/` (tools/release/package.sh), and tools/migrate.tn imports
   deps/migrate. A program beside the main one that is named like a package (tools/migrate.tn,
   examples/sql/migrate.tn) no longer hides the package: compiler/resolve/modules.tn
   locate_module skips programs (the main file, files with `fn main`) when deps/ or library/
   has the name.
2. **Done: std `sql`** (library/std/sql.tn, runtime/sql.h, docs/std/sql.md): `sql.decode_rows(raw,
   &out)` fills a T or [T] from a driver-neutral row format (pg's DataRow messages verbatim, with
   per-column formats instead of OIDs; `sql.rows` builds it value by value, for sqlite). Was:
   **A generic "rows into a struct" compiler feature**, not tied to any package name: the
   thing `sqlite.query_into` and `pg._decode_rows` both do. Candidates: a std `sql` module with
   the row-scanning intrinsic (the database/sql analogue), or a general compile-time
   field-iteration feature that lets a package write the decoder in Tern. It must keep pg's
   decode speed: benchmark against today's generated decoder (bench/, StackGrep/SkimmerDB
   query paths) before switching.
3. **sqlite**: a thin `extern "sqlite3.h" link "sqlite3"` binding in the package; the API,
   write batches (db_writer) and write-behind (db_later) rewritten in Tern on std `task`
   primitives (per-thread connections, task pinning, a background writer task). Remove the
   sqlite C from the runtime and codegen, and the `sqlite` target feature. Benchmark against
   bench/agent_app numbers (67k/s durable, 180k/s exec_later) and tests/run/std_sqlite_batch.tn.
4. **Done.** **pg**: pure Tern over std `net`/`tls`, using step 2 for decoding. Ternlang-tn/pg v0.1.0;
   migrate and sqlgen v0.2.0 list it in their tern.mod. Remove runtime/pg.h and
   the codegen intrinsic.
5. **redis**: pure Tern over std `net`/`tls`/`task` (pipelining/multiplexing as a Tern task).
   Remove its builtins from tables.tn and its C from the runtime. Benchmark pipelined
   throughput first and after.

Each step: `tern x test` (all suites), `tern run bench/guard.tn -- check` when codegen or the
runtime changes, and the dependents below building before anything deploys.

## Dependents to update when each moves

- Tern checkout: root `tern.mod` / `tern.lock`, `bench/tern.mod`, `templates/web/tern.mod`
  (the web template imports sqlite and migrate: templates/web/app/app.tn), examples/sql/,
  tests/run/migrate_*.tn, tests/run/sqlgen_*/, tests/run/std_sqlite*.tn, docs/packages/*.md
  (they mention library/NAME), llms.txt / llms-full.txt (`tern x llms`), the reference's
  package table.
- Products: ~/tern/stackgrep (app/app.tn imports migrate; pg, sqlite), ~/tern/skimmerdb
  (app/app.tn, app/import_trigram.tn, app/admin.tn import migrate; pg), ~/tern/strata.
  Each needs `tern.mod` lines + `tern get`; check their deploy builds fetch private packages
  (they already do for roost). Commit with a pathspec: peers edit these trees live.
- Releases: tools/release/package.sh bundles everything in the root `tern.mod`, so moved
  packages ship in `bundled/` automatically (offline `tern add`).

## The roost checklist (00def0a), to repeat per package

1. Create the private repo Ternlang-tn/NAME from library/NAME (keep history if practical:
   `git subtree split`), add README, LICENSE-MIT, LICENSE-APACHE, DOCS.md, tag v0.1.0.
2. Root `tern.mod` (+ `bench/tern.mod`, `templates/web/tern.mod` where used): `NAME = git@github.com:Ternlang-tn/NAME.git@v0.1.0`; `tern get`.
3. `index/packages/NAME.txt` (url, description, keywords).
4. Delete library/NAME.
5. tests/runner/suite_docs.tn already gives the docs temp dir the checkout's tern.mod and deps/; tools/llms.tn includes packages from deps/.
6. Docs: docs/packages/NAME.md paths (`deps/NAME/NAME.tn`), docs/packages/index.md, the site's packages page (generated: tools/site/main.tn reads library/ and index/packages).
7. `tern x test`, `tern x llms`, `tern run tools/site/main.tn -- --check`.
