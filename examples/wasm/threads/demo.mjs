import { load, TernError } from './primes.mjs';
for (const threads of [1, 8]) {
  const lib = await load(undefined, { threads });
  const t = performance.now();
  const n = lib.count_primes(3_000_000, 64);
  console.log(`threads=${threads}: ${n} primes in ${(performance.now() - t).toFixed(0)} ms`);
  try { lib.fail_in_task(2); } catch (e) { console.log(e instanceof TernError ? 'TernError:' : 'other:', e.message); }
  console.log('still works:', lib.count_primes(100, 4));
  lib.close();
}
