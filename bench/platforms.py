#!/usr/bin/env python3
"""Tern vs Rust on the new platforms: WebAssembly and the C boundary.

    python3 bench/platforms.py            build everything, run, print markdown tables
    RUNS=5 python3 bench/platforms.py

wasm:  the five benchmarks from bench/tern and bench/rust, compiled to wasm32-wasip1 and
       run with wasmtime (time includes wasmtime's startup and compilation of the module).
ffi:   calling C from each language (tern_call.tn / rust_call), and calling each language
       from C (host.c linked against a Tern or a Rust static library).
closures: map / filter / sort_by and a hot closure-call loop (closures/closures.tn vs
       idiomatic Rust iterators and sort_by_key).
Needs: bin/tern (./install.sh), wasmtime, the wasm toolchain (see `tern build --target wasm`), cargo with the
wasm32-wasip1 target (`rustup target add wasm32-wasip1`)."""
import os
import statistics
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
TERN = os.path.join(ROOT, 'bin', 'tern')
RUNS = int(os.environ.get('RUNS', '5'))
OUT = tempfile.mkdtemp(prefix='ternbench')
WASM_BENCHES = ['fib', 'nbody', 'sieve', 'tasks', 'trees']


def sh(cmd, cwd=None):
    r = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit(f"failed: {' '.join(cmd)}\n{r.stdout}{r.stderr}")
    return r.stdout


def measure(cmd, runs=None, warm=True):
    if warm:
        subprocess.run(cmd, capture_output=True)    # warm-up: wasmtime compiles and caches the module
    times, peak, out = [], 0, ''
    for _ in range(runs or RUNS):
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


def wasm_toolchain():
    """(clang, sysroot, resource dir or None): a wasi-sdk (WASI_SDK_PATH, /opt/wasi-sdk) or
    Homebrew's llvm + wasi-libc + wasi-runtimes, as `tern build --target wasm` finds them"""
    sdk = os.environ.get('WASI_SDK_PATH') or '/opt/wasi-sdk'
    if os.path.exists(os.path.join(sdk, 'bin', 'clang')):
        return os.path.join(sdk, 'bin', 'clang'), os.path.join(sdk, 'share', 'wasi-sysroot'), None
    brew = lambda f: subprocess.run(['brew', '--prefix', f], capture_output=True, text=True).stdout.strip()
    return (os.path.join(brew('llvm'), 'bin', 'clang'), os.path.join(brew('wasi-libc'), 'share', 'wasi-sysroot'),
            os.path.join(brew('wasi-runtimes'), 'share', 'wasi-runtimes'))


def wasm_cargo(target):
    """cargo build for a wasm target, with the wasm C toolchain for mimalloc (a C library)"""
    clang, sysroot, resource = wasm_toolchain()
    t = target.replace('-', '_')
    flags = f'--sysroot={sysroot}' + (f' -resource-dir {resource}' if resource else '')
    env = dict(os.environ, **{f'CC_{t}': clang, f'AR_{t}': os.path.join(os.path.dirname(clang), 'llvm-ar'),
                              f'CFLAGS_{t}': flags})
    r = subprocess.run(['cargo', 'build', '--release', '--offline', '-q', '--target', target],
                       cwd=os.path.join(HERE, 'rust_wasm'), env=env, capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit(f"cargo build --target {target} failed:\n{r.stderr}")


def write_runner(wasm_path):
    """x.wasm -> x.mjs: Tern's Node host for WASI-threads modules (runtime/js), which runs
    Rust's wasm32-wasip1-threads programs as well as Tern's (what `tern run --target
    wasm-threads` writes; see compiler/targets/targets.tn)"""
    js = os.path.join(ROOT, 'runtime', 'js')
    host = '\n' + open(os.path.join(js, 'host.js')).read().replace('__INITIAL__', '512').replace('__MAXIMUM__', '32768')
    name = os.path.splitext(os.path.basename(wasm_path))[0]
    out = os.path.splitext(wasm_path)[0] + '.mjs'
    with open(out, 'w') as fh:
        fh.write(open(os.path.join(js, 'run.mjs')).read().replace('__HOST__', host).replace('__NAME__', name))
    return out


def wasm():
    print("building wasm...", file=sys.stderr, flush=True)
    wasm_cargo('wasm32-wasip1')
    rows = []
    for b, rb in [(b, b) for b in WASM_BENCHES] + [('trees', 'trees_mimalloc')]:
        tw = os.path.join(OUT, f'tern_{b}.wasm')
        sh([TERN, 'build', os.path.join(HERE, 'tern', b + '.tn'), '--target', 'wasm', '-o', tw])
        rw = os.path.join(HERE, 'rust_wasm', 'target', 'wasm32-wasip1', 'release', rb + '.wasm')
        t = measure(['wasmtime', 'run', tw])
        r = measure(['wasmtime', 'run', rw])
        label = b + (' (Rust + mimalloc)' if rb != b else ' (Rust default allocator)' if b == 'trees' else '')
        rows.append((label, (t[0], t[1], os.path.getsize(tw), t[2]), (r[0], r[1], os.path.getsize(rw), r[2])))
    table("WebAssembly (wasm32-wasip1, wasmtime)", rows)


def wasm_threads():
    """Threaded wasm under Node, both through Tern's JS host (runtime/js), which runs
    any WASI-threads module: Tern's parallel blocks vs Rust's rayon (RAYON_NUM_THREADS = cores)."""
    print("building threaded wasm...", file=sys.stderr, flush=True)
    wasm_cargo('wasm32-wasip1-threads')
    cores = str(os.cpu_count())
    os.environ['RAYON_NUM_THREADS'] = os.environ['TERN_THREADS'] = cores
    rows = []
    # binary-trees twice for Rust: with mimalloc (per-thread heaps, the fair comparison) and
    # with the default allocator (wasi-libc's dlmalloc behind one global lock: ~300x slower)
    for b, rb, label in (('fib', 'fib', 'fib'), ('tasks', 'tasks', 'tasks'),
                         ('trees', 'trees_mimalloc', 'trees (Rust + mimalloc)'),
                         ('trees', 'trees', 'trees (Rust default allocator: one lock)')):
        tw = os.path.join(OUT, f'tern_threads_{b}.wasm')
        if not os.path.exists(tw):
            sh([TERN, 'build', os.path.join(HERE, 'tern', b + '.tn'), '--target', 'wasm-threads', '-o', tw])
        rw = os.path.join(OUT, f'rust_threads_{rb}.wasm')
        with open(os.path.join(HERE, 'rust_wasm', 'target', 'wasm32-wasip1-threads', 'release', rb + '.wasm'), 'rb') as src, \
                open(rw, 'wb') as dst:
            dst.write(src.read())
        # these runs are short and noisy (Node starts 14 workers each time): take more of them.
        # The default-allocator trees takes minutes a run: RUNS runs, no warm-up
        slow = rb == 'trees'
        t = measure(['node', '--no-warnings', write_runner(tw)], runs=max(RUNS, 9))
        r = measure(['node', '--no-warnings', write_runner(rw)], runs=RUNS if slow else max(RUNS, 9), warm=not slow)
        rows.append((label, (t[0], t[1], os.path.getsize(tw), t[2]), (r[0], r[1], os.path.getsize(rw), r[2])))
    table(f"Threaded WebAssembly (wasm32-wasip1-threads, Node, {cores} threads)", rows)


def ffi():
    print("building ffi...", file=sys.stderr, flush=True)
    d = os.path.join(HERE, 'ffi')
    sh(['cargo', 'build', '--release', '--offline', '-q'], cwd=os.path.join(d, 'rust_call'))
    sh(['cargo', 'build', '--release', '--offline', '-q'], cwd=os.path.join(d, 'rust_lib'))
    tc = os.path.join(OUT, 'tern_call')
    sh([TERN, 'build', os.path.join(d, 'tern_call.tn'), '-o', tc])
    tl = os.path.join(OUT, 'libtl.a')
    sh([TERN, 'build', '--lib', os.path.join(d, 'tern_lib.tn'), '-o', tl])
    ht, hr = os.path.join(OUT, 'host_tern'), os.path.join(OUT, 'host_rust')
    sh(['cc', '-O2', os.path.join(d, 'host.c'), tl, '-lm', '-lpthread', '-o', ht])
    sh(['cc', '-O2', os.path.join(d, 'host.c'), os.path.join(d, 'rust_lib', 'target', 'release', 'librust_lib.a'), '-o', hr])
    rows = []
    t, r = measure([tc]), measure([os.path.join(d, 'rust_call', 'target', 'release', 'rust_call')])
    rows.append(("calling C: 200M calls + 5M string args", (t[0], t[1], 0, t[2]), (r[0], r[1], 0, r[2])))
    t, r = measure([ht]), measure([hr])
    rows.append(("called from C: 200M calls + 2M string calls", (t[0], t[1], 0, t[2]), (r[0], r[1], 0, r[2])))
    table("The C boundary (native)", rows)


def closures():
    print("building closures...", file=sys.stderr, flush=True)
    d = os.path.join(HERE, 'closures')
    sh(['cargo', 'build', '--release', '--offline', '-q'], cwd=os.path.join(d, 'rust'))
    tb = os.path.join(OUT, 'tern_closures')
    sh([TERN, 'build', os.path.join(d, 'closures.tn'), '-o', tb])
    t, r = measure([tb]), measure([os.path.join(d, 'rust', 'target', 'release', 'closures')])
    table("Closures: map / filter / sort_by over 2M structs + 50M closure calls (native)",
          [("closures", (t[0], t[1], 0, t[2]), (r[0], r[1], 0, r[2]))])


if __name__ == '__main__':
    what = sys.argv[1:] or ['wasm', 'wasm_threads', 'ffi', 'closures']
    if 'wasm' in what:
        wasm()
    if 'wasm_threads' in what:
        wasm_threads()
    if 'ffi' in what:
        ffi()
    if 'closures' in what:
        closures()
