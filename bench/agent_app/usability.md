# Agent usability notes (diagnostic, not a benchmark)

Models have seen little Tern, so how a coding agent gets on writing it says more about Tern's
docs, errors, and templates than about the language. We watch it to find what trips agents
up, not to compare languages: each figure is one run, and model randomness is large.

## Round 1 (2026-09-29)

The Tern agent started from `tern new --template web` and met the spec (32/32), but it hit:

- no `api` template (now an alias for `roost`)
- `auth.require_jwt` answered 401 as plain text, not JSON (now JSON)
- it couldn't find how to tell a missing JSON key from `""` (`Option` fields did it already;
  now in `tern guide json` and the Claude skill)
- `tern check` on a `*_test.tn` file asked for `fn main()` (now accepted)
- the web server didn't keep HTTP/1.0 connections open, so `ab -k` hung (fixed)

It also spent a while load testing on its own, which flooded the shared machine; builder
agents are now told not to.

## Round 2 (after those fixes)

A fresh Tern agent met the spec again, and on its own chose `task.shared_map` for the lookup
cache and `exec_later` for the clicks. What it still hit:

- the skill mentioned an `api` template (fixed)
- it guessed `task.Task[int]` for a task's type, and the error had no hint (now it does)
- it read library source for the `shared_map` function names (`tern guide task` lists them)

Rerun this occasionally (after a batch of language or library changes), with a fresh agent
and the same SPEC.md, and fix what it trips on.
