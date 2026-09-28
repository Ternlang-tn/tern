# Packages, v0

Status: implemented: `tern get` (compiler/main.tn) and the module loader's `deps/` lookup
(compiler/resolve/modules.tn).

**Goal:** use someone else's Tern code from a git repository, pinned to a version, with
no registry, no version solver, and nothing new in the language. A package is a git
repository whose top level holds `.tn` files; it is imported by the name you give it.

## Files

`tern.mod`, written by you, at the project root:

```text
# name = git-url@version     (version: a tag, a branch, or a commit hash)
csv = https://github.com/someone/tern-csv@v1.2.0
geo = git@github.com:someone/geo.git@7f3c2e1
```

- `name` is what the program imports (`import csv`); letters, digits, and `_`.
- The version is everything after the last `@` (so `git@host:...` URLs work).

`tern.lock`, written by `tern get`: one line per package, sorted by name,
`name url version commit`. Commit it; it makes every checkout build the same code.

`deps/NAME/`: the package's files at that commit, without `.git`, plus `deps/NAME/.commit`
holding the commit hash. It can be committed (vendoring) or ignored and recreated from the lock.

## `tern get`

```text
tern get                      fetch every package in tern.mod into deps/ and write tern.lock
tern get NAME URL@VERSION     add (or change) a line in tern.mod, then the same
```

For each package: if `tern.lock` has it with the same url and version, the locked commit
is wanted; otherwise the version is resolved afresh. If `deps/NAME/.commit` already holds
the wanted commit, nothing happens. Otherwise the repository is cloned into a temporary
directory, the commit checked out, and its files (without `.git`) replace `deps/NAME/`.

A package may have its own `tern.mod`; its packages are fetched into the same top-level
`deps/` (flat, like Go's vendor directory). The same name with a different url or version
is an error that names both places; the fix is to pick one in your own `tern.mod`, which
always wins over a package's.

Prints `NAME VERSION COMMIT12` per package. Exit status 0, or 1 with a message
(`tern.mod:3: expected name = url@version`, a git failure, a conflict).

## Module lookup (loader change)

`import NAME` searches, in order: the standard library (`library/std/`), the first-party
packages (`library/`), the main file's directory, then `ROOT/deps/NAME.tn` and
`ROOT/deps/NAME/` where ROOT is the nearest directory at or above the main file that
contains `tern.mod`. Without a `tern.mod` nothing changes. When a module
isn't found and ROOT exists, the error says so:
``can't find module `csv` (looked in the standard library, DIR, and ROOT/deps; add it to tern.mod and run `tern get`)``.

A package's own imports resolve the same way (its siblings are other packages in `deps/`).

## Not in v0

Registries, semantic-version ranges and a solver, private-module auth beyond what git
already does, per-package subdirectories (`import csv/reader`), and checksums of the
fetched files (the commit hash already pins the content).
