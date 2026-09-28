# Part of ternc, the Tern compiler. See compiler/__init__.py for the layout.
"""The build cache, `tern test`, and `tern get` (selfhost/ternc.tn has the same, in Tern).

Build cache: a finished build (executable or library) is stored in ~/.cache/tern under a hash
of everything that went into it (the generated C, the flags, the C sources and headers from
`extern` blocks, the libraries in -L directories), so an unchanged rebuild is a file copy.

tern test: a test file's `fn test_*()` functions are run each in its own process, by a
harness: the file itself with a `main` appended that calls the test named on the command line.

tern get: see design/packages.md."""
import glob
import hashlib
import os
import re
import shutil
import subprocess
import sys
import time

CACHE_VERSION = 'tern-cache-1'
CACHE_MAX = 1000                        # entries kept (least recently used go first)


# ============================================================== build cache

def cache_dir():
    v = os.environ.get('TERN_CACHE', '')
    if v in ('0', 'off'):
        return None
    if v:
        return v
    base = os.environ.get('XDG_CACHE_HOME') or os.path.join(os.path.expanduser('~'), '.cache')
    return os.path.join(base, 'tern')


def have_cc(cc):
    return os.path.sep in cc[0] or shutil.which(cc[0]) is not None


def cache_key(csrc, flags, sources, inc_dirs, lib_dirs):
    if cache_dir() is None:
        return None
    h = hashlib.sha256()
    h.update(CACHE_VERSION.encode())
    for part in flags + ['', csrc]:
        h.update(part.encode() + b'\0')
    for path in sources:
        h.update(path.encode() + b'\0' + read_bytes(path))
    for d in inc_dirs:
        for path in sorted(glob.glob(os.path.join(d, '*.h'))):
            h.update(path.encode() + b'\0' + read_bytes(path))
    for d in lib_dirs:                  # linked libraries: name, size, and time are enough
        for path in sorted(glob.glob(os.path.join(d, 'lib*'))):
            st = os.stat(path)
            h.update(f"{path}\0{st.st_size}\0{st.st_mtime_ns}\0".encode())
    return h.hexdigest()[:40]


def read_bytes(path):
    try:
        with open(path, 'rb') as fh:
            return fh.read()
    except OSError:
        return b''


def cache_fetch(key, out):
    src = os.path.join(cache_dir(), key)
    if not os.path.isfile(src):
        return False
    tmp = f"{out}.tmp{os.getpid()}"
    try:
        shutil.copy2(src, tmp)
        os.replace(tmp, out)           # a new file: macOS caches code signatures per inode
        os.utime(src)
    except OSError:
        return False
    return True


def cache_store(key, out):
    d = cache_dir()
    try:
        os.makedirs(d, exist_ok=True)
        tmp = os.path.join(d, f"{key}.tmp{os.getpid()}")
        shutil.copy2(out, tmp)
        os.replace(tmp, os.path.join(d, key))
        entries = [os.path.join(d, e) for e in os.listdir(d) if '.' not in e]
        if len(entries) > CACHE_MAX:
            entries.sort(key=os.path.getmtime)
            for e in entries[:len(entries) - CACHE_MAX]:
                os.remove(e)
    except OSError:
        pass                            # the cache is only an optimization


# ============================================================== tern test

SKIP_DIRS = ('deps', 'build', 'node_modules')


def find_test_files(paths):
    """-> (files, missing path or None). Directories are searched recursively for *_test.tn."""
    files = []
    for p in paths or ['.']:
        if os.path.isdir(p):
            for dirpath, dirs, names in os.walk(p):
                dirs[:] = sorted(d for d in dirs if not d.startswith('.') and d not in SKIP_DIRS)
                files += [os.path.normpath(os.path.join(dirpath, n)) for n in sorted(names)
                          if n.endswith('_test.tn')]
        elif os.path.isfile(p):
            files.append(p)
        else:
            return files, p
    return files, None


def test_names(src):
    return re.findall(r'(?m)^fn (test_\w+)\([ \t]*\)[ \t]*:', src)


def harness(src, names):
    """The test file plus a main that runs the test named by its first argument."""
    out = [src if src.endswith('\n') else src + '\n', 'import os', '', 'fn main():',
           '    _tern_test = os.args()[1]']
    for i, n in enumerate(names):
        out += [f'    {"if" if i == 0 else "elif"} _tern_test == "{n}":', f'        {n}()']
    return '\n'.join(out) + '\n'


def fmt_ms(sec):
    return f"{int(sec * 1000)} ms"


def run_tests(driver, paths, opts):
    """tern test: 0 when every test passed, 1 otherwise."""
    files, missing = find_test_files(paths)
    if missing:
        print(f"tern: can't open {missing}", file=sys.stderr)
        return 66
    passed = failed = 0
    for f in files:
        p, n = run_test_file(driver, f, opts)
        passed += p
        failed += n
    if passed + failed == 0:
        where = ' '.join(paths) or '.'
        print(f"tern: no tests found in {where} (tests are `fn test_name():` in *_test.tn files)",
              file=sys.stderr)
        return 1
    if len(files) > 1:
        print(f"{'FAIL' if failed else 'ok'}: {passed} passed, {failed} failed")
    return 1 if failed else 0


def run_test_file(driver, path, opts):
    """-> (passed, failed); a compile error counts as one failure."""
    src = open(path).read()
    names = [n for n in test_names(src) if opts.filter in n]
    if not names:
        return 0, 0
    if re.search(r'(?m)^fn main\(', src):
        print(f"tern: {path} defines `fn main()`; put tests in a separate *_test.tn file", file=sys.stderr)
        return 0, 1
    kind = opts.kind
    opts.kind = 'lib'                   # check the file itself first, so errors name it
    try:
        _, _, errors = driver.compile_source(path, opts)
    except driver.CompileError as ex:
        errors = [(ex.file or path, ex.line, ex.msg)]
    opts.kind = kind
    if errors:
        driver.report_errors(errors, path, False)
        return 0, 1
    d = os.path.dirname(os.path.abspath(path))
    stem = os.path.splitext(os.path.basename(path))[0]
    main_path = os.path.join(d, f".{stem}.tern_test.tn")
    tmp = driver.tempfile.mkdtemp(prefix='tern')
    binary = os.path.join(tmp, stem)
    with open(main_path, 'w') as fh:
        fh.write(harness(src, names))
    try:
        gen, csrc, errors = driver.compile_source(main_path, opts)
        if errors:
            driver.report_errors(errors, main_path, False)
            return 0, 1
        if not driver.build(gen, csrc, opts, binary):
            return 0, 1
    finally:
        os.remove(main_path)
    passed = failed = 0
    t_file = time.perf_counter()
    for n in names:
        t0 = time.perf_counter()
        r = subprocess.run([binary, n], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        dt = time.perf_counter() - t0
        out = r.stdout.decode(errors='replace')
        if r.returncode == 0:
            passed += 1
            print(f"PASS  {n} ({fmt_ms(dt)})")
        else:
            failed += 1
            print(f"FAIL  {n} ({fmt_ms(dt)})")
            if r.returncode < 0:
                out += f"killed by signal {-r.returncode}\n"
        if out and (r.returncode != 0 or opts.verbose):
            print(''.join('    ' + line + '\n' for line in out.rstrip('\n').split('\n')), end='')
    shutil.rmtree(tmp, ignore_errors=True)
    print(f"{'FAIL' if failed else 'ok  '}  {path}: {passed} passed, {failed} failed "
          f"({fmt_ms(time.perf_counter() - t_file)})")
    sys.stdout.flush()
    return passed, failed


# ============================================================== tern get (design/packages.md)

class GetError(Exception):
    pass


def read_mod(path):
    """tern.mod -> [(name, url, version)]"""
    out = []
    for n, line in enumerate(open(path).read().split('\n'), 1):
        line = '' if line.strip().startswith('#') else line.strip()
        if not line:
            continue
        name, eq, spec = line.partition('=')
        name, spec = name.strip(), spec.strip()
        url, at, version = spec.rpartition('@')
        if not eq or not at or not url or not version or not re.fullmatch(r'[A-Za-z_][A-Za-z0-9_]*', name):
            raise GetError(f"{path}:{n}: expected `name = url@version`")
        out.append((name, url, version))
    return out


def read_lock(path):
    lock = {}
    if os.path.isfile(path):
        for line in open(path).read().split('\n'):
            parts = line.split(' ')
            if len(parts) == 4:
                lock[parts[0]] = parts[1:]
    return lock


def git(args, cwd=None):
    r = subprocess.run(['git'] + args, cwd=cwd, capture_output=True, text=True)
    if r.returncode != 0:
        raise GetError(f"git {' '.join(args)} failed: {r.stderr.strip()}")
    return r.stdout.strip()


def fetch(name, url, version, want, tmp):
    """Put the package at commit `want` (or `version` when want is '') in deps/NAME -> commit."""
    dest = os.path.join('deps', name)
    have = read_text(os.path.join(dest, '.commit'))
    if want and have == want:
        return want
    work = os.path.join(tmp, name)
    git(['clone', '--quiet', url, work])
    git(['checkout', '--quiet', want or version], cwd=work)
    commit = git(['rev-parse', 'HEAD'], cwd=work)
    if have != commit:
        shutil.rmtree(os.path.join(work, '.git'))
        with open(os.path.join(work, '.commit'), 'w') as fh:
            fh.write(commit + '\n')
        shutil.rmtree(dest, ignore_errors=True)
        os.makedirs('deps', exist_ok=True)
        shutil.move(work, dest)
    return commit


def read_text(path):
    try:
        return open(path).read().strip()
    except OSError:
        return ''


def set_mod_line(name, spec):
    lines = open('tern.mod').read().split('\n') if os.path.isfile('tern.mod') else []
    new = f"{name} = {spec}"
    for i, line in enumerate(lines):
        if line.split('=')[0].strip() == name and '=' in line:
            lines[i] = new
            break
    else:
        if lines and lines[-1] == '':
            lines.pop()
        lines.append(new)
    with open('tern.mod', 'w') as fh:
        fh.write('\n'.join(lines) + '\n')


def get(args):
    if len(args) not in (0, 2) or any(a.startswith('-') for a in args):
        print("tern: usage: tern get [NAME URL@VERSION]", file=sys.stderr)
        return 1
    import tempfile
    tmp = tempfile.mkdtemp(prefix='tern')
    try:
        if args:
            if '@' not in args[1] or not re.fullmatch(r'[A-Za-z_][A-Za-z0-9_]*', args[0]):
                raise GetError("usage: tern get NAME URL@VERSION")
            set_mod_line(args[0], args[1])
        if not os.path.isfile('tern.mod'):
            raise GetError("no tern.mod here; `tern get NAME URL@VERSION` creates one")
        lock = read_lock('tern.lock')
        todo = [(e, 'tern.mod') for e in read_mod('tern.mod')]
        chosen, locked = {}, []
        while todo:
            (name, url, version), where = todo.pop(0)
            if name in chosen:
                prev = chosen[name]
                if prev[0] != (url, version) and prev[1] != 'tern.mod':
                    raise GetError(f"`{name}` is {url}@{version} in {where} but "
                                   f"{prev[0][0]}@{prev[0][1]} in {prev[1]}; choose one in tern.mod")
                continue
            chosen[name] = ((url, version), where)
            old = lock.get(name)
            want = old[2] if old and old[:2] == [url, version] else ''
            commit = fetch(name, url, version, want, tmp)
            print(f"{name} {version} {commit[:12]}")
            locked.append(f"{name} {url} {version} {commit}")
            sub = os.path.join('deps', name, 'tern.mod')
            if os.path.isfile(sub):
                todo += [(e, sub) for e in read_mod(sub)]
        with open('tern.lock', 'w') as fh:
            fh.write(''.join(line + '\n' for line in sorted(locked)))
        return 0
    except GetError as ex:
        print(f"tern: {ex}", file=sys.stderr)
        return 1
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
