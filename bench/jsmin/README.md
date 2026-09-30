# jsmin: Tern vs esbuild, swc, terser

`jsmin.tn` (~400 lines) is a JavaScript whitespace-and-comment minifier: the
`--minify-whitespace` subset of esbuild, or swc/terser with `compress: false, mangle: false`.
It works on tokens, not an AST. That is the honest caveat: the other tools parse the whole
program and print it back, which is more work and also lets them do more (renaming, folding).

Correctness: for all 2,601 `.js/.mjs/.cjs` files in the harness's `node_modules` (43 MB), the
acorn AST of the output equals the AST of the input (`harness/astcheck.mjs`), and so does
`harness/edge.js` (ASI traps, regex vs. division, nested templates, Unicode spaces, empty statements).

Results on an Apple M4 Pro, best of 20 runs (terser: 5), in-process (no process startup):

| file | size | Tern | esbuild (Go API) | swc (@swc/core) | esbuild (JS API) | terser |
|---|---|---|---|---|---|---|
| three.webgpu.js | 2.28 MB | **5.1 ms** | 39.2 ms | 38.1 ms | 44.9 ms | 209 ms |
| react-dom-client.development.js | 1.18 MB | **2.9 ms** | 20.9 ms | 21.2 ms | 24.0 ms | 113 ms |
| lodash.js | 0.55 MB | **0.9 ms** | 7.3 ms | 7.1 ms | 9.0 ms | 38 ms |
| prettier/index.mjs | 0.64 MB | **2.0 ms** | 17.6 ms | 16.3 ms | 18.8 ms | 86 ms |

Tern runs at 330-600 MB/s, about 7-8x esbuild and swc and 40x terser. Output is 0.3-1.3%
larger than esbuild's (it keeps a line break where esbuild writes a `;`, and it doesn't
normalize quotes).

Many files (bundler-style): all 2,601 files minified in parallel and written to disk, wall
clock including process start, best of 5: **Tern 0.13 s** (`parallel for`), esbuild 0.45 s
(goroutines, Go API). Output: 29.90 MB vs 29.83 MB.

Reproduce:

```text
tern build bench/jsmin/jsmin.tn -o jsmin
cd bench/jsmin/harness && npm i && (cd gobench && go build -o esb .)
../../../jsmin --bench 20 node_modules/lodash/lodash.js
gobench/esb 20 node_modules/lodash/lodash.js
node bench.mjs swc 20 node_modules/lodash/lodash.js      # also: esbuild-js, terser
find node_modules -name '*.js' -o -name '*.mjs' -o -name '*.cjs' > files.txt
JSMIN=../../../jsmin node astcheck.mjs files.txt
```
