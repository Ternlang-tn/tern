# __NAME__

A command-line tool in Tern: counts the words in files (or stdin) and prints the most
common ones.

```sh
tern run main.tn -- --top 5 README.md    # run it
tern test                                # the tests
tern build main.tn -o __NAME__           # one binary (--target linux, linux-static, ...)
./__NAME__ --help
```

## Layout

| path | what |
|---|---|
| `main.tn` | reads the arguments and files, prints the result |
| `core/` | the `core` module (every `.tn` file in it): parsing arguments, counting; what the tests call |
| `core_test.tn` | the tests |
| `tern.mod` | packages from outside the standard library (`tern add NAME`) |
