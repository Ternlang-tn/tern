#!/usr/bin/env python3
"""Tern vs Rust on the new platforms: WebAssembly and the C boundary.

    python3 bench/platforms.py            build everything, run, print markdown tables
    RUNS=5 python3 bench/platforms.py

wasm:  the five benchmarks from bench/tern and bench/rust, compiled to wasm32-wasip1 and
       run with wasmtime (time includes wasmtime's startup and compilation of the module).
ffi:   calling C from each language (tern_call.tn / rust_call), and calling each language
       from C (host.c linked against a Tern or a Rust static library).
Needs: wasmtime, the wasm toolchain (see `ternc --target wasm`), cargo with the
wasm32-wasip1 target (`rustup target add wasm32-wasip1`)."""
import os
import statistics
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
TERNC = os.path.join(HERE, '..', 'ternc.py')
RUNS = int(os.environ.get('RUNS', '5'))
OUT = tempfile.mkdtemp(prefix='ternbench')
WASM_BENCHES = ['fib', 'nbody', 'sieve', 'tasks', 'trees']


def sh(cmd, cwd=None):
    r = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit(f"failed: {' '.join(cmd)}\n{r.stdout}{r.stderr}")
    return r.stdout


def measure(cmd):
    subprocess.run(cmd, capture_output=True)    # warm-up: wasmtime compiles and caches the module
    times, peak, out = [], 0, ''
    for _ in range(RUNS):
        t0 = time.perf_counter()
        r = subprocess.run(['/usr/bin/time', '-l'] + cmd, capture_output=True, text=True)
        times.append(time.perf_counter() - t0)
        if r.returncode != 0:
            sys.exit(f"{cmd} failed:\n{r.stderr}")
        out = r.stdout.strip().splitlines()[-1] if r.stdout.strip() else ''
        for line in r.stderr.splitlines():
            if 'maximum resident set size' in line:
                peak = max(peak, int(line.split()[0]))
    return statistics.median(times), peak, out


def table(title, rows):
    print(f"\n## {title}  (median of {RUNS} runs)\n")
    print("| benchmark | Tern | Rust | Tern vs Rust | Tern RAM | Rust RAM | Tern size | Rust size |")
    print("|---|---:|---:|---:|---:|---:|---:|---:|")
    for name, (tt, tm, tsz, tout), (rt, rm, rsz, rout) in rows:
        speed = f"{rt / tt:.2f}x faster" if tt <= rt else f"{tt / rt:.2f}x slower"
        size = lambda b: f"{b / 1024:.0f} KB" if b else "-"
        same = '' if norm(tout) == norm(rout) else '  (answers differ!)'
        print(f"| {name}{same} | {tt * 1000:.0f}ms | {rt * 1000:.0f}ms | {speed} | {tm / 2**20:.0f}MB | "
              f"{rm / 2**20:.0f}MB | {size(tsz)} | {size(rsz)} |")


def norm(out):
    words = []
    for w in out.split():
        try:
            words.append(f"{float(w):.8f}")
        except ValueError:
            words.append(w)
    return ' '.join(words)


def wasm():
    print("building wasm...", file=sys.stderr, flush=True)
    sh(['cargo', 'build', '--release', '--offline', '-q', '--target', 'wasm32-wasip1'], cwd=os.path.join(HERE, 'rust_wasm'))
    rows = []
    for b in WASM_BENCHES:
        tw = os.path.join(OUT, f'tern_{b}.wasm')
        sh([sys.executable, TERNC, 'build', os.path.join(HERE, 'tern', b + '.tn'), '--target', 'wasm', '-o', tw])
        rw = os.path.join(HERE, 'rust_wasm', 'target', 'wasm32-wasip1', 'release', b + '.wasm')
        t = measure(['wasmtime', 'run', tw])
        r = measure(['wasmtime', 'run', rw])
        rows.append((b, (t[0], t[1], os.path.getsize(tw), t[2]), (r[0], r[1], os.path.getsize(rw), r[2])))
    table("WebAssembly (wasm32-wasip1, wasmtime)", rows)


def ffi():
    print("building ffi...", file=sys.stderr, flush=True)
    d = os.path.join(HERE, 'ffi')
    sh(['cargo', 'build', '--release', '--offline', '-q'], cwd=os.path.join(d, 'rust_call'))
    sh(['cargo', 'build', '--release', '--offline', '-q'], cwd=os.path.join(d, 'rust_lib'))
    tc = os.path.join(OUT, 'tern_call')
    sh([sys.executable, TERNC, 'build', os.path.join(d, 'tern_call.tn'), '-o', tc])
    tl = os.path.join(OUT, 'libtl.a')
    sh([sys.executable, TERNC, 'build', '--lib', os.path.join(d, 'tern_lib.tn'), '-o', tl])
    ht, hr = os.path.join(OUT, 'host_tern'), os.path.join(OUT, 'host_rust')
    sh(['cc', '-O2', os.path.join(d, 'host.c'), tl, '-lm', '-lpthread', '-o', ht])
    sh(['cc', '-O2', os.path.join(d, 'host.c'), os.path.join(d, 'rust_lib', 'target', 'release', 'librust_lib.a'), '-o', hr])
    rows = []
    t, r = measure([tc]), measure([os.path.join(d, 'rust_call', 'target', 'release', 'rust_call')])
    rows.append(("calling C: 200M calls + 5M string args", (t[0], t[1], 0, t[2]), (r[0], r[1], 0, r[2])))
    t, r = measure([ht]), measure([hr])
    rows.append(("called from C: 200M calls + 2M string calls", (t[0], t[1], 0, t[2]), (r[0], r[1], 0, r[2])))
    table("The C boundary (native)", rows)


if __name__ == '__main__':
    what = sys.argv[1:] or ['wasm', 'ffi']
    if 'wasm' in what:
        wasm()
    if 'ffi' in what:
        ffi()
