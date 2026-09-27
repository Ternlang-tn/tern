// Calls the Tern library from Node: node demo.mjs
import { load, TernError } from './lib.mjs';

const lib = await load();
console.log('primes below 1,000,000:', lib.count_primes(1_000_000));
console.log('first primes:', lib.primes_json(30));
console.log(lib.greet('wörld'));
console.log('words:', lib.word_count('the quick  brown fox'));
console.log('mean:', lib.mean(1.5, 2.25), 'even(10):', lib.is_even(10n), 'even(7):', lib.is_even(7));
try {
  lib.char_at('abc', 10);
} catch (e) {
  console.log(e instanceof TernError ? 'TernError:' : 'other error:', e.message);
}
console.log('still works:', lib.char_at('abc', 1));
