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
`name url version commit h1:HASH caps=LIST` (see Security below). Commit it; it makes every
checkout build the same, verified code.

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

## Names: `tern add`, `tern search`, `tern remove`

`tools/pkg.tn` (dispatched by the driver). The index maps a short name to a repository:
`packages/NAME.txt` with `url:`, `description:`, `keywords:` lines, in `index/` of the Tern
checkout unless `$TERN_INDEX` names another directory or a git URL (cloned into
`~/.cache/tern/index`, pulled at most every 10 minutes). Versions are not in the index: `tern
add NAME` takes the repository's newest `vX.Y.Z` tag (pre-releases skipped; the default
branch's commit if there are no tags) and writes `NAME = URL@TAG` through `tern get`. Search
also lists the standard library and first-party packages (their header comment's first
sentence), so an agent learns that `pg` is built in rather than looking for a driver.

A directory module's `*_test.tn` files are skipped by the loader, so a package can ship its
tests.

## Security (supply chain)

The implementation is `tools/pkg.tn`; the index and mirror are a separate repository
(`~/tern/registry`). What each defense is for:

- **Content hashes.** `h1:` hashes every file of a package: sha256 over the lines
  `<sha256 of the file>  <path>\n`, files sorted by path. `tern get` checks the files it
  fetches and the ones already in `deps/` against `tern.lock`: a copy changed after fetching,
  a mirror that serves other files, or a source that changed is an error, never a silent update.
- **Pinned commits.** Once locked, the locked commit is fetched, not the tag, so moving a tag
  upstream changes nothing for existing users. For a first fetch through a mirror, the mirror's
  record of the hash it first saw for that version is compared with what git gives.
- **Capabilities.** `caps=` lists what a package's code can reach, from its imports: `net`
  (roost, http, net, tls, pg, redis, ...), `fs`, `os` (processes, environment), `db`, `c` (an
  `extern` block), and `dep:NAME` for other packages. An update that adds to the list is
  refused until `tern get --accept NAME`: a dependency that suddenly wants the network is how
  most hijacked packages show themselves.
- **Nothing runs on fetch or build.** Packages are source files; there are no install scripts
  or build scripts, so fetching or compiling a package never runs its code.
- **Only regular files.** A package with a symlink or special file, or over 20 MB, is refused;
  archives from a mirror are checked for absolute and `..` paths before unpacking.
- **Names.** The standard library and first-party packages are found before `deps/`, so a
  package can't shadow `crypto` or `roost`; the registry's CI rejects names one edit away from
  existing ones and flags changes to an existing name's URL for review.
- **Mirror and privacy.** `` names a mirror (it caches every version it serves, so
  a deleted repository doesn't break builds); `off` or unset means git directly. URLs matching
  `` (comma-separated prefixes) and ssh / file URLs never go to the mirror.
- **Advisories.** `tern audit` lists the packages in `tern.lock` named by an advisory in the
  index's `advisories/` directory, with the version that fixes each.

## Not in v0

A hosted registry (the index is a directory of files), semantic-version ranges and a solver, private-module auth beyond what git
already does, per-package subdirectories (`import csv/reader`), and checksums of the
fetched files (the commit hash already pins the content).
