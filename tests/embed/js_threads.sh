#!/bin/sh
# JavaScript (Node) calling a threaded Tern wasm library: parallel for on worker threads,
# and a runtime error inside a parallel task coming back as a TernError.
set -e
dir=$(mktemp -d)
"${TERN:-../../bin/tern}" build --lib --target wasm-threads ../../examples/wasm/threads/primes.tn -o "$dir/primes.wasm"
cp ../../examples/wasm/threads/demo.mjs "$dir/"
node --no-warnings "$dir/demo.mjs" | sed -E 's/ in [0-9]+ ms//'
rm -rf "$dir"
