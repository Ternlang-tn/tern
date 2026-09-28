#!/usr/bin/env python3
"""Check that the documentation's examples are true.

Every ```tern block in docs/**/*.md, README.md, and AGENTS.md is a complete program: it must
compile and run without leaks, and if an ```output block follows it, the program's
stdout must match that block exactly. ```text blocks are not checked. Two variants:

    ```tern check      compile only (servers, programs that read files or arguments)
    ```tern error      must fail to compile; an ```error block after it must equal the
                       compiler's messages as `LINE: error: ...` / `LINE: hint: ...` lines It also checks
that llms-full.txt is up to date (tools/gen_llms.py).

    python3 tests/docs.py            check everything
    python3 tests/docs.py -v         also print each block's output
    python3 tests/docs.py docs/x.md  check only these files
    python3 tests/docs.py --update   rewrite ```output / ```error blocks that differ (review the diff)
    python3 tests/docs.py --flags="--target wasm"
"""
import concurrent.futures
import glob
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
TERNC = os.path.join(ROOT, 'ternc.py')
FENCE = re.compile(r'^```(\w[\w -]*)\n(.*?)^```\s*$', re.S | re.M)


def blocks(path):
    """-> [(line, mode, source, expected output/errors or None)]; mode is run, check, or error"""
    text = open(path).read()
    found = [(m.group(1).strip(), m.group(2), text.count('\n', 0, m.start()) + 1, m.end(), m.span(2))
             for m in FENCE.finditer(text)]
    out = []
    for i, (info, body, line, end, _) in enumerate(found):
        words = info.split()
        if words[0] != 'tern':
            continue
        mode = words[1] if len(words) > 1 else 'run'
        follow = {'run': 'output', 'error': 'error'}.get(mode)
        want = span = None
        if follow and i + 1 < len(found) and found[i + 1][0] == follow and not text[end:text.find('```', end)].strip():
            want, span = found[i + 1][1], found[i + 1][4]
        out.append((line, mode, body, want, span))
    return out


def check_block(tmp, flags, n, job):
    """-> (ok, why, stdout) for one block"""
    doc, (line, mode, src, want, span) = job
    prog = os.path.join(tmp, f"doc{n}.tn")
    with open(prog, 'w') as fh:
        fh.write(src)
    cmd = 'run' if mode == 'run' else 'check'
    r = subprocess.run([sys.executable, TERNC, cmd, prog] + flags, capture_output=True, text=True,
                       env=dict(os.environ, TERN_STATS='1', DBPATH=':memory:'), cwd=tmp)
    if mode == 'error':
        got = ''.join(re.sub(r'^.*?:(\d+): ', r'\1: ', l) + '\n' for l in r.stderr.strip().splitlines()
                      if ': error: ' in l or ': hint: ' in l)
        ok = r.returncode != 0 and (want is None or got == want)
        why = 'compiled, but it should not' if r.returncode == 0 else \
            f"errors differ.\n--- expected\n{want}--- got\n{got}"
        return ok, why, got
    stats = r.stderr.strip().splitlines()[-1] if r.stderr.strip() else ''
    leak = re.search(r'(-?\d+) leaked', stats)
    ok = r.returncode == 0 and (leak is None or leak.group(1) == '0')
    why = '' if ok else f"exit {r.returncode}\n{r.stderr.strip()}"
    if ok and mode == 'run' and want is not None and r.stdout != want:
        ok = False
        why = f"output differs.\n--- expected\n{want}--- got\n{r.stdout}"
    return ok, why, r.stdout


def main():
    verbose = '-v' in sys.argv
    update = '--update' in sys.argv
    flags = []
    for a in sys.argv[1:]:
        if a.startswith('--flags='):
            flags += a[len('--flags='):].split()
    only = [a for a in sys.argv[1:] if not a.startswith('-')]
    docs = sorted(glob.glob(os.path.join(ROOT, 'docs', '**', '*.md'), recursive=True)) + \
        [os.path.join(ROOT, f) for f in ('README.md', 'AGENTS.md') if os.path.exists(os.path.join(ROOT, f))]
    failed = total = 0
    tmp = tempfile.mkdtemp(prefix='terndocs')
    if only:
        docs = [d for d in docs if any(os.path.abspath(o) == d for o in only)]
    jobs = [(doc, b) for doc in docs for b in blocks(doc)]
    total = len(jobs)
    with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count() or 4) as pool:
        results = list(pool.map(lambda nj: check_block(tmp, flags, *nj), enumerate(jobs)))
    edits = {}
    for (doc, (line, mode, src, want, span)), (ok, why, stdout) in zip(jobs, results):
        if update and not ok and span and why.startswith(('output differs', 'errors differ')):
            edits.setdefault(doc, []).append((span, stdout))
            print(f"updated {os.path.relpath(doc, ROOT)}:{line}")
            continue
        failed += not ok
        print(f"{'ok  ' if ok else 'FAIL'} {os.path.relpath(doc, ROOT)}:{line}" + ('' if ok else '\n' + why))
        if verbose and ok:
            print(stdout)
    for doc, changes in edits.items():
        text = open(doc).read()
        for (a, b), new in sorted(changes, reverse=True):
            text = text[:a] + new + text[b:]
        with open(doc, 'w') as fh:
            fh.write(text)
    print(f"{total - failed}/{total} documentation examples pass")
    if only:
        return 1 if failed else 0
    stale = subprocess.run([sys.executable, os.path.join(ROOT, 'tools', 'gen_llms.py'), '--check'],
                           capture_output=True, text=True)
    if stale.returncode != 0:
        print(stale.stdout.strip())
        failed += 1
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
