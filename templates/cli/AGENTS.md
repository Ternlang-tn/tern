# AGENTS.md

This project is written in **Tern**, a compiled, statically typed language that looks like
Python but isn't. Don't write it from memory of Python.

- Before writing code: `tern guide short` (the rules that differ from Python), and
  `tern guide TOPIC` for a section (strings, maps, arrays, structs, enums, closures, ...).
- Before calling a library: `tern guide NAME` prints its API (fs, os, json, re, time, ...).
  Don't guess function names.
- After every change: `tern check --json main.tn` (fix every error; follow each `hint`),
  then `tern test`. Both must pass before you're done. `tern fmt` for the layout.

## This project

- `main.tn` does the input and output; the logic is the `core` module in `core/` (every
  `.tn` file in a directory is one module; files in it see each other's names without
  imports). Keep new logic in `core/` and test it in `core_test.tn`.
- Errors: functions that can fail return `Result[T, str]`; `?` passes an `Err` up, and
  `main` returning `Err(msg)` prints `error: msg` and exits with status 1.
- Other packages: `tern search WORD`, then `tern add NAME` (writes `tern.mod`, fetches into
  `deps/`). Prefer the standard library when it covers it.

## Tern habits to avoid

No `None`/null (use `Option[T]`), exceptions (use `Result[T, E]` and `?`), classes (structs
plus functions; `fn f(x: Opts)` makes `x.f()` work), tuple destructuring, globals,
`range()` (`for i in 0..n:`), `append` (`push`), list comprehensions, or implicit int/float
mixing. Parameters are read-only unless declared `mut` and passed with `&`. Assignment
copies values.
