#!/usr/bin/env python3
"""Build every benchmark in Tern, Go, and Rust, check they print the same
answer, and report the best and median wall-clock time over several interleaved runs
(vs Tern compares medians)."""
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
    'nbody': [('Tern', 'tern_nbody'), ('Go', 'go_nbody'), ('Rust', 'rust_nbody')],
    # Tern's [bool] is a bit vector, so the Rust bit-vector row is the like-for-like one
    'sieve': [('Tern', 'tern_sieve'), ('Go', 'go_sieve'), ('Rust  Vec<bool>', 'rust_sieve'),
              ('Rust  bit vector (Vec<u64>)', 'rust_sieve_bits')],
    # Rust + mimalloc is the fair row (Tern ships its own allocator); system malloc for reference
    'trees': [('Tern', 'tern_trees'), ('Go', 'go_trees'), ('Rust  + mimalloc', 'rust_trees_mimalloc'),
              ('Rust  system malloc', 'rust_trees')],
}


for _rows in BENCHES.values():
    _rows.insert(1, ('Tern  --portable (TLS heap)', 'tern_portable_' + _rows[0][1][len('tern_'):]))


def sh(cmd, cwd=None, env=None):
    r = subprocess.run(cmd, cwd=cwd, env=env, capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit(f"failed: {' '.join(cmd)}\n{r.stdout}{r.stderr}")


def build():
    os.makedirs(BIN, exist_ok=True)
    tern = os.path.join(HERE, '..', 'bin', 'tern')     # built by ./install.sh
    for b in BENCHES:
        sh([tern, 'build', '--native', os.path.join(HERE, 'tern', b + '.tn'), '-o', os.path.join(BIN, 'tern_' + b)])
        sh([tern, 'build', '--native', os.path.join(HERE, 'tern', b + '.tn'), '--portable',
            '-o', os.path.join(BIN, 'tern_portable_' + b)])
    for d in ('tasks', 'tasks_batched', 'fib', 'nbody', 'sieve', 'trees'):
        sh(['go', 'build', '-o', os.path.join(BIN, 'go_' + d), './' + d], cwd=os.path.join(HERE, 'go'))
    env = dict(os.environ, RUSTFLAGS='-C target-cpu=native')     # (both tuned for this CPU: tern --native)
    sh(['cargo', 'build', '--release', '--offline', '-q'], cwd=os.path.join(HERE, 'rust'), env=env)
    for d in ('tasks', 'tasks_std', 'fib', 'nbody', 'sieve', 'sieve_bits', 'trees', 'trees_mimalloc'):
        os.replace(os.path.join(HERE, 'rust', 'target', 'release', d), os.path.join(BIN, 'rust_' + d))


def timed(cmd):
    """/usr/bin/time around cmd -> (completed process, peak RSS in bytes). BSD time (-l) reports
    bytes; GNU time (-v, Linux) reports kilobytes."""
    linux = sys.platform.startswith('linux')
    r = subprocess.run(['/usr/bin/time', '-v' if linux else '-l'] + cmd, capture_output=True, text=True)
    rss = 0
    for line in r.stderr.splitlines():
        if 'aximum resident set size' in line:
            rss = int(line.split()[-1]) * 1024 if linux else int(line.split()[0])
    return r, rss


def run_once(binary):
    t0 = time.perf_counter()
    r, peak = timed([os.path.join(BIN, binary)])
    dt = time.perf_counter() - t0
    if r.returncode != 0:
        sys.exit(f"{binary} failed:\n{r.stderr}")
    return dt, r.stdout.strip(), peak


def run(binaries):
    """Run each binary RUNS times, interleaved (a, b, c, a, b, c, ...) so background load
    hits them all alike. Returns {binary: (best, median, output, peak RSS)}."""
    times = {b: [] for b in binaries}
    outs, peaks = {}, {b: 0 for b in binaries}
    for _ in range(RUNS):
        for b in binaries:
            dt, outs[b], peak = run_once(b)
            times[b].append(dt)
            peaks[b] = max(peaks[b], peak)
    return {b: (min(times[b]), statistics.median(times[b]), outs[b], peaks[b]) for b in binaries}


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
    print(f"load average {os.getloadavg()[0]:.1f} on {os.cpu_count()} cores; best and median of {RUNS} interleaved runs")
    for bench, entries in BENCHES.items():
        if only and bench not in only:
            continue
        print(f"\n## {bench}\n")
        print(f"| {'implementation':<30} | {'best':>9} | {'median':>9} | {'vs Tern':>8} | {'peak RAM':>9} |")
        print(f"|{'-' * 32}|{'-' * 10}:|{'-' * 10}:|{'-' * 9}:|{'-' * 10}:|")
        res = run([b for _, b in entries])
        base = res[entries[0][1]][1]
        answers = {normalize(r[2]) for r in res.values()}
        for label, b in entries:
            best, med, out, peak = res[b]
            print(f"| {label:<30} | {best * 1000:>7.0f}ms | {med * 1000:>7.0f}ms | {med / base:>7.2f}x | {peak / 2**20:>7.0f}MB |")
        first = res[entries[0][1]][2]
        print(f"\nanswer: {first.splitlines()[-1]}" + ("" if len(answers) == 1 else "   MISMATCH: " + repr(answers)))
    print(f"\nload average at the end: {os.getloadavg()[0]:.1f}")


if __name__ == '__main__':
    main()
