#!/usr/bin/env python3
"""Build every benchmark in Tern, Go, and Rust, check they print the same
answer, and report median wall-clock time over several runs."""
import os
import statistics
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
BIN = os.path.join(HERE, 'bin')
RUNS = int(os.environ.get('RUNS', '5'))

# benchmark -> list of (label, binary name); every Tern entry also gets a `--portable` row
BENCHES = {
    'tasks': [('Tern  parallel for', 'tern_tasks'), ('Go    goroutine per item', 'go_tasks'),
              ('Go    batched goroutines', 'go_tasks_batched'), ('Rust  rayon par_iter', 'rust_tasks'),
              ('Rust  std scoped threads', 'rust_tasks_std')],
    'fib': [('Tern  nested parallel:', 'tern_fib'), ('Go    goroutine + WaitGroup', 'go_fib'),
            ('Rust  rayon::join', 'rust_fib')],
    'nbody': [('Tern', 'tern_nbody'), ('Go', 'go_nbody'), ('Rust', 'rust_nbody'),
              ('Rust  (length hidden)', 'rust_nbody_opaque')],
    'sieve': [('Tern', 'tern_sieve'), ('Go', 'go_sieve'), ('Rust', 'rust_sieve')],
    'trees': [('Tern', 'tern_trees'), ('Go', 'go_trees'), ('Rust', 'rust_trees'),
              ('Rust  + mimalloc', 'rust_trees_mimalloc')],
}


for _rows in BENCHES.values():
    _rows.insert(1, ('Tern  --portable (TLS heap)', 'tern_portable_' + _rows[0][1][len('tern_'):]))


def sh(cmd, cwd=None, env=None):
    r = subprocess.run(cmd, cwd=cwd, env=env, capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit(f"failed: {' '.join(cmd)}\n{r.stdout}{r.stderr}")


def build():
    os.makedirs(BIN, exist_ok=True)
    ternc = os.path.join(HERE, '..', 'ternc.py')
    for b in BENCHES:
        sh([sys.executable, ternc, 'build', os.path.join(HERE, 'tern', b + '.tn'), '-o', os.path.join(BIN, 'tern_' + b)])
        sh([sys.executable, ternc, 'build', os.path.join(HERE, 'tern', b + '.tn'), '--portable',
            '-o', os.path.join(BIN, 'tern_portable_' + b)])
    for d in ('tasks', 'tasks_batched', 'fib', 'nbody', 'sieve', 'trees'):
        sh(['go', 'build', '-o', os.path.join(BIN, 'go_' + d), './' + d], cwd=os.path.join(HERE, 'go'))
    env = dict(os.environ, RUSTFLAGS='-C target-cpu=native')
    sh(['cargo', 'build', '--release', '--offline', '-q'], cwd=os.path.join(HERE, 'rust'), env=env)
    for d in ('tasks', 'tasks_std', 'fib', 'nbody', 'nbody_opaque', 'sieve', 'trees', 'trees_mimalloc'):
        os.replace(os.path.join(HERE, 'rust', 'target', 'release', d), os.path.join(BIN, 'rust_' + d))


def run(binary):
    times, out, peak = [], None, 0
    for _ in range(RUNS):
        t0 = time.perf_counter()
        r = subprocess.run(['/usr/bin/time', '-l', os.path.join(BIN, binary)], capture_output=True, text=True)
        times.append(time.perf_counter() - t0)
        if r.returncode != 0:
            sys.exit(f"{binary} failed:\n{r.stderr}")
        out = r.stdout.strip()
        for line in r.stderr.splitlines():
            if 'maximum resident set size' in line:
                peak = max(peak, int(line.split()[0]))
    return statistics.median(times), out, peak


def normalize(out):
    """Compare float answers to 9 decimals (compilers may fuse multiply-adds differently)."""
    words = []
    for w in out.split():
        try:
            words.append(str(int(w)))
        except ValueError:
            try:
                words.append(f"{float(w):.9f}")
            except ValueError:
                words.append(w)
    return ' '.join(words)


def main():
    if '--no-build' not in sys.argv:
        print("building...", flush=True)
        build()
    only = [a for a in sys.argv[1:] if not a.startswith('--')]
    for bench, entries in BENCHES.items():
        if only and bench not in only:
            continue
        print(f"\n## {bench}  (median of {RUNS} runs)\n")
        print(f"| {'implementation':<30} | {'time':>9} | {'vs Tern':>8} | {'peak RAM':>9} |")
        print(f"|{'-' * 32}|{'-' * 11}:|{'-' * 9}:|{'-' * 10}:|")
        results = [(label, *run(b)) for label, b in entries]
        base = results[0][1]
        answers = {normalize(r[2]) for r in results}
        for label, t, out, peak in results:
            print(f"| {label:<30} | {t * 1000:>7.0f}ms | {t / base:>7.2f}x | {peak / 2**20:>7.0f}MB |")
        print(f"\nanswer: {results[0][2].splitlines()[-1]}" + ("" if len(answers) == 1 else "   MISMATCH: " + repr(answers)))


if __name__ == '__main__':
    main()
