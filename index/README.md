# The package index

`tern search` and `tern add NAME` look packages up here. A package is a git repository
whose top level holds `.tn` files (see [design/packages.md](../design/packages.md)); this
index only maps a short name to that repository, so `tern add csv` means
`tern get csv https://github.com/someone/tern-csv@<newest vX.Y.Z tag>`.

One file per package, `packages/NAME.txt`:

```text
url: https://github.com/someone/tern-csv
description: CSV reading and writing, RFC 4180
keywords: csv tsv parsing
```

- `NAME` is what programs import: lowercase letters, digits, and `_`, and not the name of a
  standard-library module or a first-party package (`tern search NAME` shows those).
- Versions come from the repository's tags (`v1.2.3`), not from this file.
- The package's API is the comment at the top of `NAME.tn`; `tern add` points people (and
  LLMs) there, so keep it to one line per public function with its signature.
- Its `*_test.tn` files are not part of it, and `tern test` in the repository should pass.

The index ships with the Tern checkout. `TERN_INDEX` points `tern` at another one: a
directory, or a git URL (cloned into `~/.cache/tern/index` and pulled at most every 10
minutes).
