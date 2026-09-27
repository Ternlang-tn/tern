#!/usr/bin/env python3
"""Checks the self-hosted compiler stages against the Python bootstrap compiler.

Stage 1 (selfhost/lexer.tn): for every .tn file in the repository, the Tern-written
lexer must produce exactly the same tokens as compiler/lexer.py.
Stage 2 (selfhost/parser.tn): the Tern-written parser must build the same AST as
compiler/parser.py (both printed as S-expressions by selfhost/astdump.tn and
compiler/astdump.py).
"""
import glob
import os
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TERNC = [sys.executable, os.path.join(ROOT, 'ternc.py')]


def main():
    tool = os.path.join(tempfile.mkdtemp(), 'tern_tokens')
    subprocess.run(TERNC + ['build', os.path.join(ROOT, 'selfhost', 'tokens.tn'), '-o', tool], check=True)
    files = sorted(f for f in glob.glob(os.path.join(ROOT, '**', '*.tn'), recursive=True) if '/target/' not in f)
    failed, t_py, t_tn, nbytes = 0, 0.0, 0.0, 0
    for f in files:
        nbytes += os.path.getsize(f)
        t0 = time.perf_counter()
        want = subprocess.run(TERNC + ['tokens', f], capture_output=True, text=True).stdout
        t1 = time.perf_counter()
        got = subprocess.run([tool, f], capture_output=True, text=True).stdout
        t2 = time.perf_counter()
        t_py += t1 - t0
        t_tn += t2 - t1
        if got != want:
            failed += 1
            wl, gl = want.splitlines(), got.splitlines()
            first = next((i for i, (a, b) in enumerate(zip(wl, gl)) if a != b), min(len(wl), len(gl)))
            print(f"MISMATCH {os.path.relpath(f, ROOT)} at token {first}: python={wl[first:first+1]} tern={gl[first:first+1]}")
    print(f"stage 1 (lexer): {len(files) - failed}/{len(files)} files identical "
          f"({nbytes // 1024} KB of source; python {t_py:.2f}s, tern {t_tn:.2f}s incl. process start)")
    failed1, failed = failed, 0
    dumper = os.path.join(os.path.dirname(tool), 'tern_astdump')
    subprocess.run(TERNC + ['build', os.path.join(ROOT, 'selfhost', 'astdump.tn'), '-o', dumper], check=True)
    t_py = t_tn = 0.0
    for f in files:
        t0 = time.perf_counter()
        want = subprocess.run([sys.executable, '-m', 'compiler.astdump', f], capture_output=True, text=True, cwd=ROOT)
        t1 = time.perf_counter()
        got = subprocess.run([dumper, f], capture_output=True, text=True)
        t2 = time.perf_counter()
        t_py += t1 - t0
        t_tn += t2 - t1
        if want.returncode not in (0, 3):  # the Python dumper crashed: that's a test failure
            failed += 1
            print(f"PYTHON DUMPER FAILED on {os.path.relpath(f, ROOT)}: {want.stderr.strip().splitlines()[-1:]}")
            continue
        if want.returncode == 3:          # the Python parser rejects it: tern must too
            if got.returncode == 0:
                failed += 1
                print(f"MISMATCH {os.path.relpath(f, ROOT)}: python rejects it, tern accepts it")
            continue
        if got.stdout != want.stdout:
            failed += 1
            wl, gl = want.stdout.splitlines(), got.stdout.splitlines()
            first = next((i for i, (a, b) in enumerate(zip(wl, gl)) if a != b), min(len(wl), len(gl)))
            print(f"MISMATCH {os.path.relpath(f, ROOT)} at item {first}:\n  python={wl[first:first+1]}\n  tern  ={gl[first:first+1]}")
    print(f"stage 2 (parser): {len(files) - failed}/{len(files)} files identical "
          f"(python {t_py:.2f}s, tern {t_tn:.2f}s incl. process start)")
    return 1 if failed1 or failed else 0


if __name__ == '__main__':
    sys.exit(main())
