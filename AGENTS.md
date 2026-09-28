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

```text
ternc.py             the Python bootstrap compiler's entry point (python3 ternc.py run|build|...)
install.sh           builds bin/tern from selfhost/ternc.tn and links it into ~/.local/bin
compiler/            the bootstrap compiler in Python; compiler/__init__.py lists each file's job
  hints.py           hints for compile errors (habits from other languages, close spellings)
runtime/             the C runtime (headers); tern_rt.h lists them
std/                 standard-library modules, documented at the top of each file
selfhost/            the compiler written in Tern: the `tern` command (ternc.tn is its driver)
docs/                the documentation: reference.md (the language on one page), grammar.md (EBNF),
                     tour/ (tutorial), guides/, std/ (one page per module), builtins.md, errors.md,
                     cli.md; _nav.md orders the site; _site/ holds its CSS and JS
tests/               run.py (main suite), docs.py (doc examples), hints.py, selfhost.py
tools/gen_llms.py    regenerates llms-full.txt
tools/build_docs.py  builds the docs website into build/site/ (--check: broken links)
examples/, bench/    example programs; benchmarks against Go and Rust
```

## Testing

Run these before finishing a change; all must pass:

```text
python3 tests/run.py                  # programs + expected output (zero leaks), rejects + exact errors, embedding
python3 tests/docs.py                 # every ```tern block in the docs runs and prints its ```output; llms-full.txt is current
python3 tools/build_docs.py --check   # no broken links between doc pages
python3 tests/hints.py                # other-language habits get the right hint
python3 tests/selfhost.py             # the self-hosted stages agree with the Python compiler
python3 tests/cli.py                  # the tern command: test/fmt/get/lsp/cache/-g, both compilers
python3 tests/run.py --target=wasm    # when touching codegen/runtime (needs the wasm toolchain, see README)
```

- `tests/run/NAME.tn` + `NAME.out`: a program and its exact stdout. `tests/reject/NAME.tn` +
  `NAME.err`: a program that must fail with exactly those errors (and hints).
  `python3 tests/run.py --update` rewrites the `.out`/`.err` files; review the diff.
- Needs `clang` (Xcode command-line tools on macOS). SQLite comes from the system.

## Conventions for compiler changes

- **Error messages** say what is wrong and how to fix it, in plain words, naming the
  variable/function involved: "can't modify parameter `n`: parameters are read-only unless
  declared `mut`". Keep them identical in meaning to what the self-hosted port prints
  (`selfhost/`), so don't put hints or suggestions that depend on the source text in
  `checker.py`; put those in `compiler/hints.py` with a case in `tests/hints.py`.
- **New language features or builtins**: document them in `docs/reference.md` with a
  runnable ` ```tern ` example and its ` ```output `, add them to the grammar if the syntax
  changed, add a run test, then `python3 tools/gen_llms.py`.
- **Docs**: every ` ```tern ` block runs (add ` ```output ` after it with the exact stdout);
  ` ```tern check ` only compiles (servers); ` ```tern error ` must fail, with the exact
  ` ```error ` lines after it. `python3 tests/docs.py docs/page.md` checks one page, and
  `python3 tools/build_docs.py --check` checks links. New pages go in `docs/_nav.md`.
- **New std modules**: a header comment listing each function with its signature (that
  comment is what LLMs read), a row in the reference's standard-library table, then
  `python3 tools/gen_llms.py`.
- If a builtin name is added, add it to the reserved list in reference §20.
- Match the surrounding code: short functions, a comment only where the reason isn't obvious.
- Performance claims go in `bench/` with a Go and Rust comparison; report losses too.
