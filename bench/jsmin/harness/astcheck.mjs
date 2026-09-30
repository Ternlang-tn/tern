import * as acorn from 'acorn';
import fs from 'fs';
import { execFileSync } from 'child_process';
const files = fs.readFileSync(process.argv[2], 'utf8').split('\n').filter(Boolean);
const strip = (k, v) => (k === 'start' || k === 'end' || k === 'raw' || k === 'loc' || k === 'range') ? undefined : (typeof v === 'bigint' ? v.toString() + 'n' : v);
function parse(src) {
  for (const sourceType of ['module', 'script']) {
    try { return JSON.stringify(acorn.parse(src, { ecmaVersion: 'latest', sourceType, allowHashBang: true, allowReturnOutsideFunction: true, allowImportExportEverywhere: true, allowAwaitOutsideFunction: true }), strip); } catch (e) { if (sourceType === 'script') return null; }
  }
}
let ok = 0, skip = 0, bad = 0, inB = 0, outB = 0;
for (const f of files) {
  const src = fs.readFileSync(f, 'utf8');
  const a = parse(src);
  if (a === null) { skip++; continue; }
  const m = execFileSync(process.env.JSMIN, [f], { maxBuffer: 1 << 30 }).toString().replace(/\n$/, '');
  const b = parse(m);
  if (a !== b) { bad++; if (bad <= 15) console.log('MISMATCH', f, b === null ? '(output does not parse)' : ''); continue; }
  ok++; inB += src.length; outB += m.length;
}
console.log(`ok ${ok}, mismatched ${bad}, skipped (acorn can't parse input) ${skip}; ${inB} -> ${outB} bytes`);
