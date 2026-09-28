// Runs the threaded Tern library off the page's main thread (the main thread may not block).
import { load, TernError } from './primes.mjs';
const libs = {};
self.onmessage = async ({ data: { limit, threads } }) => {
  try {
  libs[threads] ||= await load(undefined, { threads });
  const t = performance.now();
  const n = libs[threads].count_primes(limit, 64);
  let error = null;
  try { libs[threads].fail_in_task(2); } catch (e) { error = (e instanceof TernError ? 'TernError: ' : '') + e.message; }
  self.postMessage({ threads, n: String(n), ms: performance.now() - t, error });
  } catch (e) {
    self.postMessage({ threads, n: '0', ms: 0, error: 'failed: ' + (e && e.stack || e) });
  }
};
