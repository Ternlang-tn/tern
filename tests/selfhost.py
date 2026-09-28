#!/usr/bin/env python3
"""Checks the self-hosted compiler stages against the Python bootstrap compiler.

For every .tn file in the repository, each stage's Tern-written program must print
exactly what the Python compiler prints:

  stage 1  selfhost/lexer.tn     tokens                (compiler/astdump.py --tokens)
  stage 2  selfhost/parser.tn    the AST               (compiler/astdump.py)
  stage 3a selfhost/modules.tn   the resolved program  (compiler/astdump.py --resolved)
  stage 3b selfhost/checker.tn   the checked, typed program and its errors
                                                      (compiler/astdump.py --typed)
  stage 4  selfhost/cgen*.tn     the generated C       (compiler/astdump.py --c / --c-lib)

Exit status 3 from either side means "this program is rejected" (both must agree);
any other failure of the Python side is a test failure, never a skip.
"""
import glob
import os
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TERNC = [sys.executable, os.path.join(ROOT, 'ternc.py')]
PY = [sys.executable, '-m']


def build(src, out):
    subprocess.run(TERNC + ['build', os.path.join(ROOT, 'selfhost', src), '-o', out], check=True)


def compare(stage, files, python_cmd, tern_cmd):
    failed, t_py, t_tn = 0, 0.0, 0.0
    for f in files:
        t0 = time.perf_counter()
        want = subprocess.run(python_cmd(f), capture_output=True, text=True, cwd=ROOT)
        t1 = time.perf_counter()
        got = subprocess.run(tern_cmd(f), capture_output=True, text=True, cwd=ROOT)
        t2 = time.perf_counter()
        t_py += t1 - t0
        t_tn += t2 - t1
        name = os.path.relpath(f, ROOT)
        if want.returncode not in (0, 3):
            failed += 1
            print(f"PYTHON SIDE FAILED ({stage}) on {name}: {want.stderr.strip().splitlines()[-1:]}")
            continue
        if want.returncode == 3 or got.returncode != 0:
            if want.returncode != got.returncode or want.stdout != got.stdout:
                failed += 1
                print(f"MISMATCH ({stage}) {name}: python exit {want.returncode} {want.stdout.strip()[:120]!r}, "
                      f"tern exit {got.returncode} {(got.stdout + got.stderr).strip()[-200:]!r}")
            continue
        if got.stdout != want.stdout:
            failed += 1
            wl, gl = want.stdout.splitlines(), got.stdout.splitlines()
            first = next((i for i, (a, b) in enumerate(zip(wl, gl)) if a != b), min(len(wl), len(gl)))
            print(f"MISMATCH ({stage}) {name} at item {first}:\n  python={wl[first:first+1]}\n  tern  ={gl[first:first+1]}")
    print(f"{stage}: {len(files) - failed}/{len(files)} files identical "
          f"(python {t_py:.2f}s, tern {t_tn:.2f}s incl. process start)")
    return failed


def main():
    only = sys.argv[1:]
    # the builtin tables the self-hosted compiler uses are generated from compiler/types.py
    subprocess.run([sys.executable, os.path.join(ROOT, 'selfhost', 'gen_tables.py')], check=True)
    tmp = tempfile.mkdtemp()
    files = sorted(f for f in glob.glob(os.path.join(ROOT, '**', '*.tn'), recursive=True) if '/target/' not in f)
    failed = 0
    if not only or '1' in only:
        build('tokens.tn', os.path.join(tmp, 'tokens'))
        failed += compare('stage 1 (lexer)', files, lambda f: PY + ['compiler.astdump', '--tokens', f],
                          lambda f: [os.path.join(tmp, 'tokens'), f])
    if not only or '2' in only:
        build('astdump_main.tn', os.path.join(tmp, 'astdump'))
        failed += compare('stage 2 (parser)', files, lambda f: PY + ['compiler.astdump', f],
                          lambda f: [os.path.join(tmp, 'astdump'), f])
    if not only or '3a' in only:
        build('resolved.tn', os.path.join(tmp, 'resolved'))
        failed += compare('stage 3a (modules)', files, lambda f: PY + ['compiler.astdump', '--resolved', f],
                          lambda f: [os.path.join(tmp, 'resolved'), ROOT, f])
    if (not only or '3b' in only) and os.path.exists(os.path.join(ROOT, 'selfhost', 'checked.tn')):
        build('checked.tn', os.path.join(tmp, 'checked'))
        failed += compare('stage 3b (checker)', files, lambda f: PY + ['compiler.astdump', '--typed', f],
                          lambda f: [os.path.join(tmp, 'checked'), ROOT, f])
    if (not only or '4' in only) and os.path.exists(os.path.join(ROOT, 'selfhost', 'emitc.tn')):
        build('emitc.tn', os.path.join(tmp, 'emitc'))
        failed += compare('stage 4 (C code)', files, lambda f: PY + ['compiler.astdump', '--c', f],
                          lambda f: [os.path.join(tmp, 'emitc'), ROOT, f])
        libs = [f for f in files if 'export fn' in open(f).read()]
        failed += compare('stage 4 (C code, --lib)', libs, lambda f: PY + ['compiler.astdump', '--c-lib', f],
                          lambda f: [os.path.join(tmp, 'emitc'), ROOT, f, '--lib'])
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
