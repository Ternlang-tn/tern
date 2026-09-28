#!/usr/bin/env python3
"""Tests of the `tern` command itself, run against both compilers: flags and commands,
`tern test`, `tern fmt`, the build cache, debug builds, `tern get`, and the language server.

    python3 tests/cli.py                   ternc.py, and bin/tern if it exists
    python3 tests/cli.py --tern PATH       ternc.py and the tern binary at PATH
    python3 tests/cli.py --python-only

Prints one line per check and exits with status 1 if any failed."""
import glob
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HERE = os.path.join(ROOT, 'tests', 'cli')
failed = 0


def check(name, cond, detail=''):
    global failed
    print(f"{'ok  ' if cond else 'FAIL'} {name}" + ('' if cond else f"\n     {detail}"))
    failed += not cond


def run(cmd, args, cwd=None, env=None, stdin=None):
    return subprocess.run(cmd + args, capture_output=True, text=True, cwd=cwd, input=stdin,
                          env=dict(os.environ, **(env or {})))


def hygiene(label, cmd, tmp):
    r = run(cmd, ['bulid', 'x.tn'])
    check(f"{label}: unknown command", r.returncode == 1 and 'did you mean `build`' in r.stderr, r.stderr)
    r = run(cmd, ['build', 'x.tn', '--nativ'])
    check(f"{label}: unknown flag", r.returncode == 1 and 'did you mean `--native`' in r.stderr, r.stderr)
    r = run(cmd, ['check', 'x.tn', '-o'])
    check(f"{label}: flag without value", r.returncode == 1 and '-o needs a value' in r.stderr, r.stderr)
    r = run(cmd, ['version'])
    check(f"{label}: version", r.returncode == 0 and re.match(r'tern \d+\.\d+\.\d+\nroot: ', r.stdout), r.stdout)
    r = run(cmd, ['--help'])
    check(f"{label}: help lists every flag", r.returncode == 0 and all(
        f in r.stdout for f in ['--target', '--native', '--debug', '--no-cache', '--filter', '--json', '--portable']))
    r = run(cmd, ['check', os.path.join(tmp, 'missing.tn')])
    check(f"{label}: missing file", r.returncode == 66 and "can't open" in r.stderr, r.stderr)


def unit_tests(label, cmd):
    r = run(cmd, ['test', 'test/failing.tn'], cwd=HERE)
    lines = [re.sub(r'\(\d+ ms\)', '(T)', x) for x in r.stdout.splitlines()]
    want = ['PASS  test_add (T)', 'PASS  test_print_passes (T)', 'FAIL  test_wrong (T)',
            '    before the check', '    FAIL: eq_int: got 4, want 5', 'FAIL  test_runtime_error (T)',
            '    runtime error (line 20): index 3 out of bounds (length 1)',
            '      in test_runtime_error <- main',
            'FAIL  test/failing.tn: 2 passed, 2 failed (T)']
    check(f"{label}: test reports failures", r.returncode == 1 and lines == want, '\n'.join(lines))
    r = run(cmd, ['test', '-v', '--filter', 'print', 'test/failing.tn'], cwd=HERE)
    check(f"{label}: test --filter -v", r.returncode == 0 and '    quiet unless -v' in r.stdout
          and 'test_add' not in r.stdout, r.stdout)
    r = run(cmd, ['test'], cwd=HERE)
    check(f"{label}: test discovers *_test.tn", r.returncode == 0 and 'pass_test.tn: 2 passed' in r.stdout
          and 'failing' not in r.stdout, r.stdout + r.stderr)
    leftovers = glob.glob(os.path.join(HERE, 'test', '.*.tn'))
    check(f"{label}: test cleans up its harness", not leftovers, leftovers)


def formatter(label, cmd, tmp):
    for src in sorted(glob.glob(os.path.join(HERE, 'fmt', '*.tn'))):
        if src.endswith('.expected.tn'):
            continue
        name = os.path.basename(src)[:-3]
        want = open(src[:-3] + '.expected.tn').read()
        r = run(cmd, ['fmt', '-'], stdin=open(src).read())
        check(f"{label}: fmt {name}", r.stdout == want, r.stdout + r.stderr)
        r = run(cmd, ['fmt', '-'], stdin=want)
        check(f"{label}: fmt {name} is idempotent", r.stdout == want)
    path = os.path.join(tmp, 'messy.tn')
    with open(path, 'w') as fh:
        fh.write('fn main():\n  x=1+2\n  print( x )\n')
    r = run(cmd, ['fmt', '--check', path])
    check(f"{label}: fmt --check", r.returncode == 1 and path in r.stdout, r.stdout + r.stderr)
    r = run(cmd, ['fmt', path])
    check(f"{label}: fmt rewrites", r.returncode == 0 and open(path).read() == 'fn main():\n    x = 1 + 2\n    print(x)\n')


def cache_and_debug(label, cmd, tmp):
    prog = os.path.join(tmp, 'hello.tn')
    with open(prog, 'w') as fh:
        fh.write('fn square(n: int) int:\n    return n * n\n\nfn main():\n    print(square(7))\n')
    cache = os.path.join(tmp, f"cache-{label}")
    env = {'TERN_CACHE': cache}
    out = os.path.join(tmp, 'hello')
    r1 = run(cmd, ['build', prog, '-o', out], env=env)
    entries = os.listdir(cache) if os.path.isdir(cache) else []
    os.remove(out)
    r2 = run(cmd, ['build', prog, '-o', out], env=env)
    check(f"{label}: build cache stores and reuses", r1.returncode == r2.returncode == 0 and len(entries) == 1
          and os.listdir(cache) == entries and run([out], []).stdout == '49\n', r1.stderr + r2.stderr)
    r = run(cmd, ['build', '--no-cache', prog, '-o', out], env={'TERN_CACHE': os.path.join(tmp, 'unused')})
    check(f"{label}: --no-cache", r.returncode == 0 and not os.path.exists(os.path.join(tmp, 'unused')))
    r = run(cmd, ['build', '-g', prog, '-o', out + '_g'])
    c = open(out + '_g.tern.c').read() if os.path.exists(out + '_g.tern.c') else ''
    check(f"{label}: -g keeps the C with #line directives", r.returncode == 0 and f'#line 2 "{prog}"' in c,
          r.stderr)


def packages(label, cmd, tmp):
    pkg = os.path.join(tmp, f'pkg-{label}')
    os.makedirs(pkg)
    with open(os.path.join(pkg, 'greet.tn'), 'w') as fh:
        fh.write('fn hello(name: str) str:\n    return "hello " + name\n')
    git = ['git', '-c', 'user.email=t@example.com', '-c', 'user.name=t']
    for a in (['init', '-q'], ['add', '.'], ['commit', '-qm', 'v1'], ['tag', 'v1']):
        subprocess.run(git + a, cwd=pkg, check=True, capture_output=True)
    app = os.path.join(tmp, f'app-{label}')
    os.makedirs(app)
    with open(os.path.join(app, 'main.tn'), 'w') as fh:
        fh.write('import greet\n\nfn main():\n    print(greet.hello("deps"))\n')
    r = run(cmd, ['get', 'greet', f'file://{pkg}@v1'], cwd=app)
    lock = open(os.path.join(app, 'tern.lock')).read() if os.path.exists(os.path.join(app, 'tern.lock')) else ''
    check(f"{label}: get fetches and locks", r.returncode == 0 and re.match(r'greet file://\S+ v1 [0-9a-f]{40}\n$', lock)
          and os.path.exists(os.path.join(app, 'deps', 'greet', 'greet.tn'))
          and not os.path.exists(os.path.join(app, 'deps', 'greet', '.git')), r.stdout + r.stderr + lock)
    r = run(cmd, ['run', 'main.tn'], cwd=app)
    check(f"{label}: import from deps/", r.stdout == 'hello deps\n', r.stdout + r.stderr)
    r = run(cmd, ['get'], cwd=app)
    check(f"{label}: get again is a no-op", r.returncode == 0 and r.stdout.startswith('greet v1 '), r.stderr)
    with open(os.path.join(app, 'tern.mod'), 'a') as fh:
        fh.write('broken line\n')
    r = run(cmd, ['get'], cwd=app)
    check(f"{label}: bad tern.mod line", r.returncode == 1 and 'tern.mod:2: expected `name = url@version`' in r.stderr,
          r.stderr)


def cc_logger(tmp):
    """A C compiler that logs its arguments, then runs clang."""
    path = os.path.join(tmp, 'cc-log.sh')
    with open(path, 'w') as fh:
        fh.write('#!/bin/sh\nfor a in "$@"; do printf "%s\\n" "$a"; done > "$CC_LOG"\nexec clang "$@"\n')
    os.chmod(path, 0o755)
    return path


def link_lines(compilers, tmp):
    """The same program is compiled and linked with the same flags by both compilers."""
    if len(compilers) < 2:
        return
    for dynamic in ('', '1'):
        what = 'std_tls' + (', TERN_OPENSSL_DYNAMIC=1' if dynamic else '')
        seen = []
        for label, cmd in compilers:
            log = os.path.join(tmp, f'cc-{label}.log')
            r = run(cmd, ['build', '--no-cache', 'tests/run/std_tls/main.tn', '-o', os.path.join(tmp, 'tls')],
                    cwd=ROOT, env={'CC': cc_logger(tmp), 'CC_LOG': log, 'TERN_OPENSSL_DYNAMIC': dynamic})
            args = open(log).read().split('\n') if os.path.exists(log) else []
            seen.append([a for a in args if not a.startswith(tmp) and not a.endswith('.c')])
            check(f"{label}: builds {what}", r.returncode == 0, r.stderr[-400:])
        check(f"both compilers pass clang the same flags ({what})", seen[0] == seen[1],
              f"{seen[0]}\n     {seen[1]}")
        if dynamic:
            check("TERN_OPENSSL_DYNAMIC=1 links -lssl", '-lssl' in seen[0] and not any(
                a.endswith('libssl.a') for a in seen[0]), seen[0])


def lsp(label, cmd):
    server = cmd + ['lsp']
    r = subprocess.run([sys.executable, os.path.join(HERE, 'lsp_test.py')] + server, capture_output=True, text=True)
    check(f"{label}: lsp", r.returncode == 0, r.stdout[-800:] + r.stderr[-400:])


def main():
    args = sys.argv[1:]
    compilers = [('python', [sys.executable, os.path.join(ROOT, 'ternc.py')])]
    tern = os.path.join(ROOT, 'bin', 'tern')
    if '--tern' in args:
        tern = args[args.index('--tern') + 1]
    if '--python-only' not in args and os.path.exists(tern):
        compilers.append(('tern', [tern]))
    tmp = tempfile.mkdtemp(prefix='terncli')
    try:
        for label, cmd in compilers:
            hygiene(label, cmd, tmp)
            unit_tests(label, cmd)
            formatter(label, cmd, tmp)
            cache_and_debug(label, cmd, tmp)
            packages(label, cmd, tmp)
            lsp(label, cmd)
        link_lines(compilers, tmp)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    print(f"{'FAIL' if failed else 'ok'}: {failed} failed")
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
