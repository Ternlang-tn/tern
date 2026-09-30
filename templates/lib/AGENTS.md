# AGENTS.md

This is a **Tern** package (a library other Tern programs import as `__NAME__`). Tern is a
compiled, statically typed language that looks like Python but isn't. Don't write it from
memory of Python.

- Before writing code: `tern guide short` (the rules that differ from Python), and
  `tern guide TOPIC` for a section (strings, maps, arrays, structs, enums, generics, ...).
- Before calling a library: `tern guide NAME` prints its API (json, fs, re, ...). Don't
  guess function names.
- After every change: `tern test` (it type-checks too; `tern check --json __NAME___test.tn`
  gives the errors as JSON), then `tern fmt`.

## This package

- Every top-level `.tn` file is part of the module `__NAME__` (they see each other's names);
  `*_test.tn` files are the tests and aren't shipped.
- The comment at the top of `__NAME__.tn` is the documentation: one line per public
  function with its signature. Update it with every API change; it's what users and LLMs
  read. Names starting with `_` are private to the package.
- Every public function gets a test in `__NAME___test.tn`.
- A new version is a git tag (`v0.2.0`); don't break a function's signature in a minor one.

## Tern habits to avoid

No `None`/null (use `Option[T]`), exceptions (use `Result[T, E]` and `?`), classes (structs
plus functions), tuple destructuring, globals, `range()` (`for i in 0..n:`), `append`
(`push`), list comprehensions, or implicit int/float mixing. Parameters are read-only
unless declared `mut` and passed with `&`. Assignment copies values.
