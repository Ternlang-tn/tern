# __NAME__

A Tern package: URL slugs from titles. The API is documented at the top of `__NAME__.tn`.

## Using it

In your project (the package index, or straight from git):

```sh
tern add __NAME__                                        # when it's in the index
tern get __NAME__ https://github.com/YOU/__NAME__@v0.1.0  # any git repository
```

```tern
import __NAME__

fn main():
    print(__NAME__.slug("Hello, World!"))   # hello-world
```

## Developing it

```sh
tern test                    # the tests
tern fmt                     # the standard layout
git tag v0.1.0 && git push --tags     # a version others can pin
```

Every `.tn` file at the top of this repository is part of the package, except the
`*_test.tn` files. Packages this one needs go in its own `tern.mod`; they're fetched into
the user's `deps/` along with it.
