#!/bin/sh
# JavaScript (Node) calling a Tern library compiled to WebAssembly through the generated loader.
set -e
command -v node >/dev/null || { echo "node not installed"; exit 1; }
dir=$(mktemp -d)
"${TERN:-../../bin/tern}" build --lib --target wasm ../../examples/wasm/lib.tn -o "$dir/lib.wasm"
cp ../../examples/wasm/demo.mjs "$dir/"
node "$dir/demo.mjs"
rm -rf "$dir"
