#!/usr/bin/env python3
"""Tasks and channels: Tern vs Rust (tokio) vs Go. Builds each benchmark in all three,
checks they print the same answer, then runs them interleaved (Tern, Rust, Go, Tern, ...)
so background load hits all three alike. Reports the best and median wall time and the
peak memory (max RSS) of RUNS runs each.

    python3 bench/async/run.py            # all benchmarks
    python3 bench/async/run.py mpsc       # one
"""
import os
import statistics
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
BIN = os.path.join(HERE, 'bin')
RUNS = int(os.environ.get('RUNS', '5'))
BENCHES = {
    'spawn': 'spawn 1M tasks, join them all',
    'pingpong': 'two tasks bounce a counter 1M times over two channels',
    'mpsc': '8 producers x 1M messages into one channel (capacity 1024), one consumer',
    'timers': '100k tasks each sleep 10ms',
    'idle': '100k tasks all waiting at once (each sleeps 1s): memory per waiting task',
}
# (label, binary prefix, extra environment). main() is a task in Tern and a goroutine in Go.
# In Rust, #[tokio::main]'s own future runs on the main thread, not a worker, so every channel
# hand-off with a worker crosses threads: pingpong and mpsc spawn their body as a task
# instead. spawn, timers and idle measured faster spawning from the main thread, so they
# stay there (each Rust version uses its faster placement).
# The "1 thread" rows pin each runtime to one worker: channel hand-offs then never cross
# threads, which is the best case for pingpong.
IMPLS = [
    ('Tern', 'tern_', {}),
    ('Rust tokio', 'rust_', {}),
    ('Go', 'go_', {}),
    ('Tern, 1 thread', 'tern_', {'TERN_ASYNC_THREADS': '1'}),
    ('Rust tokio, 1 worker', 'rust_', {'TOKIO_WORKER_THREADS': '1'}),
    ('Go, GOMAXPROCS=1', 'go_', {'GOMAXPROCS': '1'}),
]


def sh(cmd, cwd=None, env=None):
    r = subprocess.run(cmd, cwd=cwd, env=env, capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit(f"failed: {' '.join(cmd)}\n{r.stdout}{r.stderr}")


def build(names):
    os.makedirs(BIN, exist_ok=True)
    tern = os.path.join(HERE, '..', '..', 'bin', 'tern')     # built by ./install.sh
    for b in names:
        sh([tern, 'build', os.path.join(HERE, 'tern', b + '.tn'), '-o', os.path.join(BIN, 'tern_' + b)])
        sh(['go', 'build', '-o', os.path.join(BIN, 'go_' + b), './' + b], cwd=os.path.join(HERE, 'go'))
    sh(['cargo', 'build', '--release', '--offline', '-q'], cwd=os.path.join(HERE, 'rust'))
    for b in names:
        os.replace(os.path.join(HERE, 'rust', 'target', 'release', b), os.path.join(BIN, 'rust_' + b))


def run_once(binary, extra):
    """-> (seconds, stdout, peak RSS in bytes). BSD time (-l) reports bytes; GNU time (-v) kilobytes."""
    linux = sys.platform.startswith('linux')
    t0 = time.perf_counter()
    r = subprocess.run(['/usr/bin/time', '-v' if linux else '-l', os.path.join(BIN, binary)], capture_output=True,
                       text=True, timeout=120, env={**os.environ, **extra})
    dt = time.perf_counter() - t0
    if r.returncode != 0:
        sys.exit(f"{binary} failed:\n{r.stdout}{r.stderr}")
    rss = 0
    for line in r.stderr.splitlines():
        if 'aximum resident set size' in line:
            rss = int(line.split()[-1]) * 1024 if linux else int(line.split()[0])
    return dt, r.stdout.strip(), rss


def main():
    names = [a for a in sys.argv[1:] if a in BENCHES] or list(BENCHES)
    build(names)
    load = os.getloadavg()[0]
    print(f"# tasks and channels: best / median of {RUNS} runs, interleaved (load average {load:.1f})\n")
    for b in names:
        res = {label: ([], [], None) for label, _, _ in IMPLS}
        for _ in range(RUNS):
            for label, prefix, extra in IMPLS:
                dt, out, rss = run_once(prefix + b, extra)
                ts, rs, _ = res[label]
                ts.append(dt)
                rs.append(rss)
                res[label] = (ts, rs, out)
        outs = {res[label][2] for label, _, _ in IMPLS}
        if len(outs) != 1:
            sys.exit(f"{b}: implementations disagree: {outs}")
        print(f"## {b}: {BENCHES[b]}\n")
        print("| | best | median | peak memory |")
        print("|---|---:|---:|---:|")
        best = min(min(res[label][0]) for label, _, _ in IMPLS)
        for label, _, _ in IMPLS:
            ts, rs, _ = res[label]
            mark = '**' if min(ts) == best else ''
            print(f"| {label} | {mark}{min(ts) * 1000:.0f} ms{mark} | {statistics.median(ts) * 1000:.0f} ms | {max(rs) / 1e6:.1f} MB |")
        print()
    print(f"(load average at the end: {os.getloadavg()[0]:.1f}; {os.cpu_count()} cores)")


if __name__ == '__main__':
    main()
