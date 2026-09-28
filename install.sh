#!/bin/sh
# Builds the `tern` command (the self-hosted compiler, selfhost/ternc.tn) into bin/tern and
# links it into ~/.local/bin (or $1). After the first install, tern rebuilds itself:
#     ./install.sh             or     tern build selfhost/ternc.tn -o bin/tern
set -e
cd "$(dirname "$0")"
mkdir -p bin
if [ -x bin/tern ]; then
    bin/tern build selfhost/ternc.tn -o bin/tern.new
else                             # first build: the Python bootstrap compiler
    python3 ternc.py build selfhost/ternc.tn -o bin/tern.new
fi
mv bin/tern.new bin/tern
dest="${1:-$HOME/.local/bin}"
mkdir -p "$dest"
ln -sf "$PWD/bin/tern" "$dest/tern"
echo "installed $dest/tern -> $PWD/bin/tern"
case ":$PATH:" in *":$dest:"*) ;; *) echo "note: $dest is not on your PATH";; esac
