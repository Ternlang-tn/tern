#!/bin/sh
# Builds the `tern` command (the compiler, compiler/main.tn) into bin/tern and links it into
# ~/.local/bin (or $1). The compiler is written in Tern, so it is built by the previous
# bin/tern. On a fresh checkout (or when bin/tern is too old to build the current compiler)
# it starts from bootstrap/ternc.c: the compiler as one C file, which needs only a C compiler.
set -e
cd "$(dirname "$0")"
mkdir -p bin
export TERN_ROOT="$PWD"
if [ -x bin/tern ] && bin/tern build compiler/main.tn -o bin/tern.new 2>/dev/null; then
    :
else
    echo "building the compiler from bootstrap/ternc.c (stage 0)..."
    # (clang: the generated C uses its vector extensions; on Linux `cc` is often gcc)
    cc="${CC:-$(command -v clang || echo cc)}"
    "$cc" -O1 -std=gnu11 -w -Icompiler -Icompiler/diag -Icompiler/format -Icompiler/lsp \
        bootstrap/ternc.c compiler/diag/cli.c compiler/format/fmt_io.c compiler/lsp/lsp_io.c \
        -o bin/tern0 -lm -lpthread
    bin/tern0 build compiler/main.tn -o bin/tern.new
    rm -f bin/tern0
fi
mv bin/tern.new bin/tern
dest="${1:-$HOME/.local/bin}"
mkdir -p "$dest"
ln -sf "$PWD/bin/tern" "$dest/tern"
echo "installed $dest/tern -> $PWD/bin/tern"
case ":$PATH:" in *":$dest:"*) ;; *) echo "note: $dest is not on your PATH";; esac
