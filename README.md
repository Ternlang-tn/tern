# Tern

A compiled language that reads like Python and runs faster than Rust. Built for code that AI
agents write: familiar syntax, compiler errors that say what to write instead, and no garbage
collector, no lifetimes, no data races.

```python
struct Order:
    item: str
    qty: int
    price: float

fn total(orders: [Order]) float:
    t = 0.0
    for o in orders:
        t += float(o.qty) * o.price
    return t

fn main():
    orders = [Order("tea", 2, 3.5), Order("scone", 3, 2.25)]
    print(f"total {total(orders)}")
```

**Experimental.** The language will change.

## Benchmarks

| | Tern | Rust | Go |
|---|---|---|---|
| n-body | **896 ms** | 982 ms | 2,671 ms |
| binary-trees | **326 ms** | 343 ms | 1,559 ms |
| JSON encode + decode | **172 ms** | 249 ms | 809 ms |
| word count | **122 ms** | 166 ms | 207 ms |
| sort | **169 ms** | 255 ms | 1,870 ms |
| HTTP server, one thread | **169k req/s** | 149k | 115k |

Full results, including where Rust still wins, are in [bench/results.md](bench/results.md).

## Getting started

```sh
curl -fsSL https://ternlang.dev/install.sh | sh
tern new hello && cd hello
tern run main.tn
```

On Windows, in PowerShell: `irm https://ternlang.dev/install.ps1 | iex` ([more](docs/guides/windows.md)).
macOS and Linux need clang (`xcode-select --install`, or `apt install clang`). All commands:
[docs/cli.md](docs/cli.md).

## What's included

- Parallel loops and tasks, with races caught at compile time
- HTTP server and client, TLS, JSON, regex, SQLite and Redis built in
- Packages (`tern add`) for the [roost](https://github.com/Ternlang-tn/roost) web framework,
  [PostgreSQL](https://github.com/Ternlang-tn/pg) and [typed SQL](https://github.com/Ternlang-tn/sqlgen)
- macOS, Linux, Windows, WebAssembly, iOS and Android targets
- Calls C directly, and builds libraries for C, Swift, Kotlin, Python and JavaScript

## Docs

- [docs/reference.md](docs/reference.md): the whole language on one page
- [docs/](docs/): tour, guides, standard library
- [llms.txt](llms.txt): the reference packaged for LLMs
- [AGENTS.md](AGENTS.md): working on the compiler

## License

MIT or Apache-2.0
