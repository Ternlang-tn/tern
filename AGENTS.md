# AGENTS.md

Instructions for AI coding agents (and people) working in this repository. There are two
jobs here: **writing Tern programs**, and **changing the Tern compiler**.

## Writing Tern programs

Tern is not Python, even though it looks like it. Before writing any `.tn` code, read
[docs/reference.md](docs/reference.md) (or run `tern guide`; `guide strings`,
`guide maps`, etc. print one topic). Section 0 lists the rules that trip people up, and
section 19 maps constructs from other languages to Tern.

The loop that works:

```text
tern check --json prog.tn               # {"ok": false, "errors": [{"file", "line", "message", "hint", "source"}]}
tern run prog.tn                        # compile and run; runtime errors exit with status 2
```

- Fix every reported error; the checker reports all of them at once (syntax errors stop at the first).
- Read the `hint`: it usually says exactly what to write (e.g. `push` for `append`, `0..n` for `range(n)`).
- Don't guess functions that aren't in the reference: there is no `xs.sort()` (use `xs.sorted()`), `range()`,
  `append()`, `int("3")`, `str(array)`, or format specs.

## Philosophy: Tern all the way down

Like Rust (rustc and std are Rust), Tern is written in Tern. C has two jobs and only two:

- **The compiler's output.** codegen emits C so clang/LLVM can optimize it for every target,
  the way rustc emits LLVM IR. That stays.
- **A thin runtime core** for what a language can't do for itself: the allocator, stack
  switching, the scheduler, system calls, SIMD intrinsics, the panic path, and vendored
  libraries (zstd, libdeflate, aws-lc). Rust links the same kind of C.

Everything else is Tern: parsers, formats, protocols, std modules. New library code is
written in Tern, never as a new `runtime/*.h` + builtin. Code that is C today (http/web
parsing, term, strings...) moves to Tern as it is touched, as `re` (175f832), `toml`, `url`,
`html` and `json` did. A port lands only when it gives the same output as the C one (fuzz them
against each other) and matches or beats it on speed and peak RSS in `bench/`. If the Tern
version is slower, fix the compiler or add a primitive (as bytes16 / `std simd` was added for
`re`), not a C escape hatch.

## Repository layout

Everything is Tern (plus the C runtime); there is no Python compiler. Like rustc, the compiler
builds itself: `./install.sh` builds `bin/tern` with the previous `bin/tern`, or on a fresh
checkout from `bootstrap/ternc.c` (the compiler as one C file; see bootstrap/README.md).

```text
compiler/            the compiler, in Tern: the `tern` command. Each directory is one module:
  main.tn            the driver: commands, flags, build cache, `tern test`, `tern get`
  syntax/            lexer, parser, AST (ast.tn), AST printer (astdump.tn)
  resolve/           module loader: imports, tern.mod / deps/
  checker/           types, builtin tables (tables.tn: every builtin and std C function), checker
  codegen/           C code generator (cgen*.tn)
  targets/           native, wasm, linux, ios, android...: toolchains, running, the wasm JS loader
  diag/              error reporting; hints.tn: hints for habits from other languages
  lsp/, format/      language server; formatter
runtime/             the C runtime (headers; tern_rt.h lists them); runtime/js/: wasm hosts
library/std/         the standard library, documented at the top of each file
library/roost/, pg/, ...  first-party packages, imported by name like std (`import roost`)
bootstrap/ternc.c    stage 0: the compiler as C, for a checkout with no `tern` binary
docs/                the documentation: reference.md (the language on one page), grammar.md (EBNF),
                     tour/ (tutorial), guides/, std/ (one page per std module), packages/ (one per first-party
                     package), builtins.md, errors.md,
                     cli.md; _nav.md orders the site; _site/ holds its CSS and JS
tests/               run/ reject/ embed/ cli/ (golden files and fixtures), runner/ (the test suites, in Tern)
tools/new.tn         `tern new`: copies a project template from templates/ (cli, web, lib)
tools/repl.tn        `tern repl`: the interactive prompt (recompiles the session per input)
tools/pkg.tn         `tern add` / `remove` / `search` (the package index is index/)
tools/openapi_client.tn  `tern openapi-client`: a typed client package from an OpenAPI 3 spec
tools/llms.tn        regenerates llms-full.txt and llms.txt's module lists (`tern x llms`)
tools/site/          builds the ternlang.dev website into build/site/ (main.tn; --check: broken links):
                     the docs under docs/, plus the hand-written pages in docs/_home/ (home, ternts, 404)
                     deploy.sh: builds the site (docs included) and pushes to Ternlang-tn/ternlang.dev (GitHub Pages)
templates/           what `tern new` starts projects from; each passes `tern test` and `tern fmt --check`
editor/              editor support: vscode/, and claude/ (a Claude Code plugin whose skill teaches agents Tern)
examples/, bench/    example programs; benchmarks against Go and Rust
```

## Testing

Run these before finishing a change; all must pass. After changing `compiler/`, rebuild the
compiler first (`tern x build`, or `./install.sh`).

roost, auth, grpc, queue, openapi and sentry are packages of their own (private repos
Ternlang-tn/NAME): run `tern get` once in the checkout (and in `bench/`) so tests, docs and
examples can import them; `tern get` again after their versions change in `tern.mod`.

```text
tern x test                  # every suite: run, hints, docs, cli, bootstrap
tern x test run              # programs + expected output (zero leaks), rejects + exact errors, embedding
tern x test docs             # every ```tern block in the docs runs and prints its ```output; llms.txt/llms-full.txt are current
tern x test hints            # other-language habits get the right hint
tern x test cli              # the tern command: test/fmt/get/lsp/cache/-g
tern x test bootstrap        # stage 0 builds the compiler, which reaches a fixed point
tern x docs --check          # no broken links between doc pages
tern x llms                  # after touching docs/, library/, examples/, or llms.txt: regenerate llms*.txt
tern x test run --target=wasm   # when touching codegen/runtime (needs the wasm toolchain, see README)
TERN_MIGRATE_STRESS=1 tern x test run   # when touching runtime/async.h or thread-locals: moves tasks at every wait
tern run bench/guard.tn -- check       # when touching codegen/runtime: instructions, peak RSS and output of the compute
                                        # benchmarks vs bench/guard_baseline.json (`-- record` after an intended change)
```

`tern x` runs `tools/x.tn`; the suites themselves are `tests/runner/` (`tern run
tests/runner/main.tn -- SUITE` also works).

Several agents often share one machine, so leave room for the others:

- One heavy job at a time (a compiler build, a suite, Docker, a benchmark); check free memory first.
- Stop the servers, watchers and containers you started, by exact PID, and delete your own scratch
  files, clones and worktrees when you're done. Ask before deleting anything you didn't make.
- Don't point `TERN_CACHE` at a new directory for each task: each becomes a cache of its own. The
  shared one keeps itself under 512 MB.

- `tests/run/NAME.tn` + `NAME.out`: a program and its exact stdout. `tests/reject/NAME.tn` +
  `NAME.err`: a program that must fail with exactly those errors (and hints).
  `tern x test run --update` rewrites the `.out`/`.err` files; review the diff.
- `run` and `all` (every suite) test `$TERN`, else `bin/tern`.
- Needs `clang` (Xcode command-line tools on macOS). SQLite comes from the system.
- The compiler is built by the previous compiler, so a new builtin can't be used by
  `compiler/`, or by a std module the compiler imports (os, fs, time, json), in the same step
  that registers it. Register it in `compiler/checker/tables.tn` (and the runtime), rebuild
  `bin/tern`, then use it; regenerate `bootstrap/ternc.c` if stage 0 can no longer build the
  compiler.

## Conventions for compiler changes

- **Error messages** say what is wrong and how to fix it, in plain words, naming the
  variable/function involved: "can't modify parameter `n`: parameters are read-only unless
  declared `mut`". Hints or suggestions that depend on the source text go in
  `compiler/diag/hints.tn` (not the checker), with a case in `tests/runner/hint_cases.tn`.
- **New language features or builtins**: document them in `docs/reference.md` with a
  runnable ` ```tern ` example and its ` ```output `, add them to the grammar if the syntax
  changed, add a run test, then `tern x llms`.
- **Docs**: every ` ```tern ` block runs (add ` ```output ` after it with the exact stdout);
  ` ```tern check ` only compiles (servers); ` ```tern error ` must fail, with the exact
  ` ```error ` lines after it. `tern run tests/runner/main.tn -- docs docs/page.md` checks one page, and
  `tern run tools/site/main.tn -- --check` checks links (`tern run tools/site/main.tn` builds the site). New pages go in `docs/_nav.md`.
- **New std modules** (`library/std/`) or packages (`library/NAME/`): a header comment listing
  each function with its signature (that comment is what LLMs read), a row in the reference's
  standard-library table, then `tern x llms`. C functions behind them are
  registered in `compiler/checker/tables.tn`.
- If a builtin name is added, add it to the list in reference §20 (Builtin names).
- **Runtime thread-locals**: declare them `TERN_TLS(decl)`, with a field and a `#define` in
  `struct tern_tb` (runtime/base.h), never plain `static __thread`. A waiting task may move to
  another thread, and the C compiler may keep a TLS address across the wait; slot-based ones
  are rebased with the task's frames. State that must stay with one thread for a while (a
  SQLite transaction) pins the task instead (`tern_task_pin`).
- **llms.txt and llms-full.txt** are what other LLMs read to write Tern, so keep them current
  in the same change: run `tern x llms` after editing docs/, library/ (std or a package), the
  examples it lists, or llms.txt itself, and commit the result. It rewrites llms-full.txt and
  llms.txt's module lists and fails on a broken link in llms.txt; the rest of llms.txt is
  hand-written, so update its summary and links when a doc page or major feature is added.
  `tern x test docs` fails while either file is stale.
- Match the surrounding code: short functions, a comment only where the reason isn't obvious.
- Performance claims go in `bench/` with a Go and Rust comparison; report losses too.
