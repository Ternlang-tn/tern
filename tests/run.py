#!/usr/bin/env python3
"""Tern test suite.

tests/run/*.tn (and tests/run/<dir>/main.tn): compiled with memory stats, run, and
compared with the .out file next to it; any leak fails the test.
tests/reject/*.tn: must fail to compile with exactly the errors in the .err file.
tests/embed/*.sh: host programs (C, Python) that call into a Tern library; stdout vs .out.

    python3 tests/run.py            run everything
    python3 tests/run.py --update   rewrite .out/.err files from current results
    python3 tests/run.py --flags="--portable"    pass extra flags to ternc for the run tests
    python3 tests/run.py --mobile                also run tests/mobile (Swift on the iOS Simulator,
                                                 JNI on an Android emulator)
    python3 tests/run.py --target=wasm           run the run tests on another target
                                                 (tests using features the target lacks are skipped)
"""
import glob
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
TERNC = os.path.join(HERE, '..', 'ternc.py')


def run(args, env=None):
    return subprocess.run([sys.executable, TERNC] + args, capture_output=True, text=True,
                          env=dict(os.environ, **(env or {})), cwd=HERE)


def main():
    update = '--update' in sys.argv
    flags = []
    for a in sys.argv[1:]:
        if a.startswith('--flags='):
            flags += a[len('--flags='):].split()
        elif a.startswith('--target='):
            flags += ['--target', a[len('--target='):]]
    if flags and update:
        print("--update only works with the default flags and target")
        return 2
    failed = skipped = 0
    cases = sorted(glob.glob(os.path.join(HERE, 'run', '*.tn')) + glob.glob(os.path.join(HERE, 'run', '*', 'main.tn')))
    for path in cases:
        name = os.path.relpath(path, HERE)
        expect_file = path[:-3] + '.out'
        wasm = any(f.startswith('wasm') for f in flags)
        if wasm and '# native only' in open(path).read().split('\n', 1)[0]:
            skipped += 1
            print(f"skip {name}: native only (stack overflow detection needs guard pages)")
            continue
        r = run(['run', path] + flags, {'TERN_STATS': '1', 'DBPATH': ':memory:'})
        if r.returncode != 0 and 'not available on' in r.stderr:
            skipped += 1
            print(f"skip {name}: {r.stderr.strip().splitlines()[0].split('error: ')[-1]}")
            continue
        err_file = path[:-3] + '.err'
        if os.path.exists(err_file):   # expects a runtime error: exit 2, stdout, and stderr
            err = ''.join(l + '\n' for l in r.stderr.splitlines() if not l.startswith('-- memory:'))
            if update and r.returncode == 2:
                open(expect_file, 'w').write(r.stdout)
                open(err_file, 'w').write(err)
            want = open(expect_file).read() if os.path.exists(expect_file) else ''
            ok = r.returncode == 2 and err == open(err_file).read() and r.stdout == want
            failed += not ok
            print(f"{'ok  ' if ok else 'FAIL'} {name}" + ('' if ok else f"\n{r.stdout[-1000:]}{r.stderr[-2000:]}"))
            continue
        out = r.stdout
        stats = r.stderr.strip().splitlines()[-1] if r.stderr.strip() else ''
        leak = re.search(r'(-?\d+) leaked', stats)
        ok = r.returncode == 0 and leak is not None and leak.group(1) == '0'
        if update and ok:
            open(expect_file, 'w').write(out)
        want = open(expect_file).read() if os.path.exists(expect_file) else None
        ok = ok and want == out
        failed += not ok
        print(f"{'ok  ' if ok else 'FAIL'} {name}" + ('' if ok else f"\n{r.stderr[-2000:]}"))
    for path in sorted(glob.glob(os.path.join(HERE, 'reject', '*.tn'))):
        if os.path.basename(path) == 'models.tn':
            continue
        name = os.path.relpath(path, HERE)
        expect_file = path[:-3] + '.err'
        r = run(['check', path])
        errs = '\n'.join(re.sub(r'^.*?:(\d+): ', r'\1: ', l) for l in r.stderr.strip().splitlines()) + '\n'
        if update and r.returncode != 0:
            open(expect_file, 'w').write(errs)
        want = open(expect_file).read() if os.path.exists(expect_file) else None
        ok = r.returncode != 0 and want == errs
        failed += not ok
        print(f"{'ok  ' if ok else 'FAIL'} {name}" + ('' if ok else f"\n{errs}"))
    embeds = [] if flags else sorted(glob.glob(os.path.join(HERE, 'embed', '*.sh')))
    if '--mobile' in sys.argv:     # needs an iOS Simulator and an Android emulator/device
        embeds += sorted(glob.glob(os.path.join(HERE, 'mobile', '*.sh')))
    for path in embeds:
        # a host program in another language calls into a Tern library
        name = os.path.relpath(path, HERE)
        r = subprocess.run(['sh', path], capture_output=True, text=True, cwd=os.path.dirname(path),
                           env=dict(os.environ, TERN_STATS='1'))
        expect_file = path[:-3] + '.out'
        if update and r.returncode == 0:
            open(expect_file, 'w').write(r.stdout)
        want = open(expect_file).read() if os.path.exists(expect_file) else None
        ok = r.returncode == 0 and want == r.stdout
        failed += not ok
        print(f"{'ok  ' if ok else 'FAIL'} {name}" + ('' if ok else f"\n{r.stdout[-1500:]}{r.stderr[-1500:]}"))
    total = len(cases) + len(glob.glob(os.path.join(HERE, 'reject', '*.tn'))) - 1 + len(embeds)
    print(f"\n{total - failed - skipped} passed, {failed} failed" + (f", {skipped} skipped" if skipped else ""))
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
