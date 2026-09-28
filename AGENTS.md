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
- Don't guess functions that aren't in the reference: there is no `sort()`, `sum()`, `range()`,
  `append()`, `int("3")`, `str(array)`, or format specs.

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
library/web/, queue/, pg/   first-party packages, imported by name like std (`import web`)
bootstrap/ternc.c    stage 0: the compiler as C, for a checkout with no `tern` binary
docs/                the documentation: reference.md (the language on one page), grammar.md (EBNF),
                     tour/ (tutorial), guides/, std/ (one page per module), builtins.md, errors.md,
                     cli.md; _nav.md orders the site; _site/ holds its CSS and JS
tests/               run/ reject/ embed/ cli/ (golden files and fixtures), runner/ (the test suites, in Tern)
tools/llms.tn        regenerates llms-full.txt
tools/site/          builds the docs website into build/site/ (main.tn; --check: broken links)
examples/, bench/    example programs; benchmarks against Go and Rust
```

## Testing

Run these before finishing a change; all must pass. After changing `compiler/`, rebuild the
compiler first (`tern x build`, or `./install.sh`).

```text
tern x test                  # every suite: run, hints, docs, cli, bootstrap
tern x test run              # programs + expected output (zero leaks), rejects + exact errors, embedding
tern x test docs             # every ```tern block in the docs runs and prints its ```output; llms-full.txt is current
tern x test hints            # other-language habits get the right hint
tern x test cli              # the tern command: test/fmt/get/lsp/cache/-g
tern x test bootstrap        # stage 0 builds the compiler, which reaches a fixed point
tern x docs --check          # no broken links between doc pages
tern x test run --target=wasm   # when touching codegen/runtime (needs the wasm toolchain, see README)
```

`tern x` runs `tools/x.tn`; the suites themselves are `tests/runner/` (`tern run
tests/runner/main.tn -- SUITE` also works).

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
  changed, add a run test, then `tern run tools/llms.tn`.
- **Docs**: every ` ```tern ` block runs (add ` ```output ` after it with the exact stdout);
  ` ```tern check ` only compiles (servers); ` ```tern error ` must fail, with the exact
  ` ```error ` lines after it. `tern run tests/runner/main.tn -- docs docs/page.md` checks one page, and
  `tern run tools/site/main.tn -- --check` checks links (`tern run tools/site/main.tn` builds the site). New pages go in `docs/_nav.md`.
- **New std modules** (`library/std/`) or packages (`library/NAME/`): a header comment listing
  each function with its signature (that comment is what LLMs read), a row in the reference's
  standard-library table, then `tern run tools/llms.tn`. C functions behind them are
  registered in `compiler/checker/tables.tn`.
- If a builtin name is added, add it to the reserved list in reference §20.
- Match the surrounding code: short functions, a comment only where the reason isn't obvious.
- Performance claims go in `bench/` with a Go and Rust comparison; report losses too.
