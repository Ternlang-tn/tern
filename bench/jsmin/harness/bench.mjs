import fs from 'fs';
import { minifySync } from '@swc/core';
import { minify as terser } from 'terser';
import * as esbuild from 'esbuild';
const [tool, reps, ...files] = process.argv.slice(2);
for (const f of files) {
  const src = fs.readFileSync(f, 'utf8');
  let best = Infinity, size = 0;
  for (let r = 0; r < +reps; r++) {
    const t0 = process.hrtime.bigint(); let out;
    if (tool === 'swc') out = minifySync(src, { compress: false, mangle: false, module: f.endsWith('.mjs') || f.includes('three') ? true : undefined, format: { comments: false } }).code;
    else if (tool === 'terser') out = (await terser(src, { compress: false, mangle: false, module: true, format: { comments: false } })).code;
    else if (tool === 'esbuild-js') out = esbuild.transformSync(src, { minifyWhitespace: true, legalComments: 'none' }).code;
    const t = Number(process.hrtime.bigint() - t0) / 1e6;
    if (t < best) best = t; size = Buffer.byteLength(out);
  }
  console.log(`${tool}\t${f.split('/').pop()}\t${src.length}\t${size}\t${best.toFixed(2)}ms\t${Math.round(src.length / best / 1e3)} MB/s`);
}
