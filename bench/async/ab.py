#!/usr/bin/env python3
"""A/B check for runtime changes on the channel benchmarks (pingpong, mpsc): the Tern
binaries built from the current runtime vs a saved baseline, with Rust tokio and Go
alongside, interleaved, at default threads and at 1 thread.

    python3 bench/async/ab.py save            build Tern from the current runtime as the baseline
    python3 bench/async/ab.py                 rebuild and compare (RUNS, default 9)
    python3 bench/async/ab.py --linux save    the same in the Linux Docker container (4 CPUs;
    python3 bench/async/ab.py --linux         baselines kept in bench/linux/out/ab/)
"""
import os
import shutil
import statistics
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
BENCHES = ['pingpong', 'mpsc']
RUNS = int(os.environ.get('RUNS', '9'))


def linux():
    """re-run this script inside the tern-bench-linux container (see bench/linux/run.py)"""
    out = os.path.join(ROOT, 'bench', 'linux', 'out')
    os.makedirs(out, exist_ok=True)
    subprocess.run(['docker', 'build', '-q', '-t', 'tern-bench-linux', os.path.join(ROOT, 'bench', 'linux')],
                   check=True, stdout=subprocess.DEVNULL)
    args = [a for a in sys.argv[1:] if a != '--linux']
    script = ("tar -C /src --no-wildcards-match-slash --exclude=.git --exclude='./*/target' --exclude='./*/*/target' "
              "--exclude='./*/*/*/target' --exclude='./bin' --exclude='./bench/*/bin' --exclude='./bench/*/bin_*' -cf - . | tar -C /work -xf - && "
              "cd /work && ./install.sh /usr/local/bin >/dev/null && (cd bench/async/rust && cargo fetch -q) && "
              f"RUNS={RUNS} AB_DIR=/out/ab python3 -u bench/async/ab.py {' '.join(args)}")
    subprocess.run(['docker', 'run', '--rm', '--cpuset-cpus=0-3', '-v', f'{ROOT}:/src:ro', '-v', f'{out}:/out',
                    '-v', 'tern-bench-cargo:/usr/local/cargo/registry', 'tern-bench-linux', 'bash', '-c', script], check=True)


def sh(cmd, cwd=None):
    r = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit(f"failed: {' '.join(cmd)}\n{r.stdout}{r.stderr}")


def main():
    if '--linux' in sys.argv:
        return linux()
    d = os.environ.get('AB_DIR', os.path.join(HERE, 'bin', 'ab'))
    os.makedirs(d, exist_ok=True)
    tag = 'base' if 'save' in sys.argv else 'new'
    for b in BENCHES:
        sh([os.path.join(ROOT, 'bin', 'tern'), 'build', os.path.join(HERE, 'tern', b + '.tn'),
            '-o', os.path.join(d, f'tern_{tag}_{b}')])
    if tag == 'base':
        print(f"baseline saved in {d}")
        return
    sh(['cargo', 'build', '--release', '-q'], cwd=os.path.join(HERE, 'rust'))
    for b in BENCHES:
        shutil.copy(os.path.join(HERE, 'rust', 'target', 'release', b), os.path.join(d, f'rust_{b}'))
        sh(['go', 'build', '-o', os.path.join(d, f'go_{b}'), './' + b], cwd=os.path.join(HERE, 'go'))
    impls = [('Tern base', 'tern_base_', {}), ('Tern new', 'tern_new_', {}), ('Rust tokio', 'rust_', {}), ('Go', 'go_', {}),
             ('Tern base, 1 thread', 'tern_base_', {'TERN_ASYNC_THREADS': '1'}),
             ('Tern new, 1 thread', 'tern_new_', {'TERN_ASYNC_THREADS': '1'}),
             ('Rust tokio, 1 worker', 'rust_', {'TOKIO_WORKER_THREADS': '1'}), ('Go, 1 thread', 'go_', {'GOMAXPROCS': '1'})]
    print(f"load average {os.getloadavg()[0]:.1f}, {os.cpu_count()} cores, {RUNS} interleaved runs")
    for b in BENCHES:
        ts = {label: [] for label, _, _ in impls}
        for _ in range(RUNS):
            for label, prefix, env in impls:
                path = os.path.join(d, prefix + b)
                if not os.path.exists(path):
                    continue
                t0 = time.perf_counter()
                subprocess.run([path], check=True, capture_output=True, env={**os.environ, **env}, timeout=120)
                ts[label].append(time.perf_counter() - t0)
        print(f"\n{b}")
        for label, _, _ in impls:
            if ts[label]:
                print(f"  {label:22} best {min(ts[label]) * 1000:6.0f} ms   median {statistics.median(ts[label]) * 1000:6.0f} ms")
    print(f"\nload average at the end {os.getloadavg()[0]:.1f}")


if __name__ == '__main__':
    main()
