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

Same program in each language, same output, Apple M4 Pro:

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

Needs clang (Xcode command-line tools on macOS, `apt install clang` on Linux). On Windows, run
`irm https://ternlang.dev/install.ps1 | iex` in PowerShell instead ([more](docs/guides/windows.md)).

```sh
./install.sh                # builds the compiler and puts `tern` on your PATH
tern new hello && cd hello
tern run main.tn
```

```sh
tern run prog.tn            # compile and run
tern build prog.tn -o prog  # a native binary
tern check prog.tn          # just the checks (--json for tools)
tern test                   # run *_test.tn
tern build --target wasm prog.tn
```

## What's included

- Parallel loops and tasks, with races caught at compile time
- `roost` web framework, PostgreSQL, SQLite, Redis, typed SQL (`tern sqlgen`)
- WebAssembly, Linux, macOS, iOS and Android targets
- Calls C directly, and builds libraries for C, Swift, Kotlin, Python and JavaScript

## Docs

- [docs/reference.md](docs/reference.md): the whole language on one page
- [docs/](docs/): tour, guides, standard library
- [llms.txt](llms.txt): the reference packaged for LLMs
- [AGENTS.md](AGENTS.md): working on the compiler

## License

MIT or Apache-2.0
