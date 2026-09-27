# Part of ternc, the Tern compiler. See compiler/__init__.py for the layout.
import os
import subprocess
import sys
import tempfile

from .checker import Checker
from .codegen import CGen
from .errors import CompileError
from .modules import load_program
from . import targets

USAGE = """ternc: spike compiler for Tern, a language with no references.

Every value behaves like a copy (copy-on-write underneath), mutation only
happens through `mut` parameters marked with `&` at the call site, and
`parallel:` blocks are checked for data races at compile time.
Compiles Tern -> C -> native code (clang -O3).

    python3 ternc.py run   prog.tn            compile and run
    python3 ternc.py build prog.tn -o prog    compile to a binary
    python3 ternc.py check prog.tn            only type/safety check
    python3 ternc.py emit  prog.tn            print generated C

    -o out          output file         -- args     arguments for `run`
    -l lib, -L dir  link a C library    -I dir      C header search path
    --portable      heap found through thread-local storage (any thread can run Tern code)
    --lib           build a static library (libx.a) and a C header (x.h) of its `export fn`s
    --shared        build a shared library (.dylib / .so) and a C header
    --target t      native (default), wasm, ios, ios-sim, android
                    (on wasm, --lib builds a .wasm module + a JavaScript loader .mjs)"""

# ============================================================== driver

class Options:
    def __init__(self):
        self.out = None
        self.libs, self.lib_dirs, self.inc_dirs = [], [], []   # -l / -L / -I
        self.run_args = []                                     # after `--`
        self.portable = False
        self.kind = 'exe'                                      # exe | lib (static) | shared
        self.target = targets.get('native')


def parse_args(argv):
    """ternc <cmd> <file.tn> [-o out] [-l lib] [-L dir] [-I dir] [--target t] [-- program args]"""
    o = Options()
    rest = []
    i = 0
    while i < len(argv):
        a = argv[i]
        if a == '--':
            o.run_args = argv[i + 1:]
            break
        if a in ('--portable', '--lib', '--shared'):
            if a == '--portable':
                o.portable = True
            else:
                o.kind = a[2:]
            i += 1
            continue
        if a.startswith('--target'):
            if '=' in a:
                name = a.split('=', 1)[1]
                i += 1
            elif i + 1 < len(argv):
                name = argv[i + 1]
                i += 2
            else:
                raise SystemExit("ternc: --target needs a value")
            try:
                o.target = targets.get(name)
            except targets.TargetError as ex:
                raise SystemExit(f"ternc: {ex}")
            continue
        if a in ('-o', '-l', '-L', '-I'):
            if i + 1 >= len(argv):
                raise SystemExit(f"ternc: {a} needs a value")
            v = argv[i + 1]
            i += 2
        elif a[:2] in ('-l', '-L', '-I') and len(a) > 2:
            a, v = a[:2], a[2:]
            i += 1
        else:
            rest.append(a)
            i += 1
            continue
        if a == '-o':
            o.out = v
        else:
            {'-l': o.libs, '-L': o.lib_dirs, '-I': o.inc_dirs}[a].append(v)
    return rest, o


FEATURE_NAMES = {'sqlite': '`import db` (SQLite)', 'http': '`http.serve` (the web server)'}


def compile_source(path, opts=None):
    """-> (code generator, C source, errors)"""
    opts = opts or Options()
    structs, fns = load_program(path)
    checker = Checker(structs, fns)
    checker.lib = opts.kind != 'exe'
    errors = checker.check()
    if errors:
        return None, None, errors
    gen = CGen(structs, fns, checker.array_types, checker.map_types)
    gen.fn_types = checker.fn_types
    gen.lib = opts.kind != 'exe'        # a library runs on its host's threads: always portable
    gen.modes += opts.target.modes()
    if (opts.portable or gen.lib) and 'TERN_PORTABLE' not in gen.modes:
        gen.modes.append('TERN_PORTABLE')
    csrc = gen.program()
    t = opts.target
    for feature, used in (('sqlite', gen.uses_sqlite), ('http', gen.uses_http)):
        if used and feature not in t.features:
            errors.append((path, 1, f"{FEATURE_NAMES[feature]} is not available on {t.name}"))
    return gen, csrc, errors


def build(gen, csrc, opts, out):
    """Compile the generated C (plus any C sources from `extern` blocks) for the target:
    an executable, a static library (+ header), or a shared library (+ header).
    On wasm, a library is a .wasm module plus a JavaScript loader (.mjs) and types (.d.ts)."""
    t = opts.target
    tmpdir = tempfile.mkdtemp(prefix='tern')
    cfile = os.path.join(tmpdir, 'prog.c')
    with open(cfile, 'w') as fh:
        fh.write(csrc)
    sources, incs, links = gen.c_build_inputs()
    cc = t.cc()
    cflags = ['-O3'] + t.cflags(opts.kind) + ['-std=gnu11', '-w'] + [f"-I{d}" for d in incs + opts.inc_dirs]
    ldflags = [f"-L{d}" for d in opts.lib_dirs] + links + [f"-l{l}" for l in opts.libs] + t.libs(gen.uses_sqlite, opts.kind)
    if t.name == 'wasm' and opts.kind != 'exe':
        if not run_cc(cc + cflags + [cfile] + sources + ['-o', out] + ldflags, cfile):
            return False
        from . import jsgen
        jsgen.write_loader(gen, out)
        return True
    if opts.kind == 'lib':
        objs = []
        for n, src in enumerate([cfile] + sources):
            obj = os.path.join(tmpdir, f"o{n}.o")
            if not run_cc(cc + cflags + ['-fvisibility=hidden', '-c', src, '-o', obj], cfile):
                return False
            objs.append(obj)
        if os.path.exists(out):
            os.remove(out)
        if subprocess.run(t.ar() + ['rcs', out] + objs).returncode != 0:
            return False
    elif opts.kind == 'shared':
        if not run_cc(cc + cflags + ['-fPIC', '-shared', '-fvisibility=hidden', cfile] + sources +
                      ['-o', out] + ldflags, cfile):
            return False
    elif not run_cc(cc + cflags + [cfile] + sources + ['-o', out] + ldflags, cfile):
        return False
    if opts.kind != 'exe':
        write_header(gen, out, ldflags)
    return True


def run_cc(cmd, cfile):
    if subprocess.run(cmd).returncode != 0:
        print(f"C compiler failed; generated code is at {cfile}", file=sys.stderr)
        return False
    return True


def lib_name(out):
    """libgame.a -> game"""
    base = os.path.basename(out).split('.')[0]
    return base[3:] if base.startswith('lib') and len(base) > 3 else base


def write_header(gen, out, ldflags):
    path = os.path.join(os.path.dirname(os.path.abspath(out)), lib_name(out) + '.h')
    text = gen.c_header(lib_name(out))
    if ldflags:
        text = text.replace('#ifndef', f"// link with: {' '.join(ldflags)}\n#ifndef", 1)
    with open(path, 'w') as fh:
        fh.write(text)


def default_output(opts, path):
    stem = os.path.splitext(os.path.basename(path))[0]
    t = opts.target
    if opts.kind == 'exe':
        return stem + t.exe_ext
    if t.name == 'wasm':
        return stem + '.wasm'
    return f"lib{stem}" + ('.a' if opts.kind == 'lib' else t.shared_ext())


def main(argv):
    if len(argv) >= 2 and argv[0] == 'tokens':       # token dump (compared with the self-hosted lexer)
        from .lexer import lex
        for t in lex(open(argv[1]).read(), argv[1]):
            val = '_' if t.val is None else repr(t.val) if isinstance(t.val, float) else str(t.val)
            val = val.replace('\\', '\\\\').replace('\n', '\\n').replace('\t', '\\t').replace('\r', '\\r')
            print(t.line, t.kind, val)
        return 0
    if len(argv) < 2 or argv[0] not in ('run', 'build', 'check', 'emit'):
        print(USAGE.strip(), file=sys.stderr)
        return 64
    rest, opts = parse_args(argv[1:])
    cmd, path = argv[0], rest[0] if rest else None
    if path is None:
        print(USAGE.strip(), file=sys.stderr)
        return 64
    if not os.path.isfile(path):
        print(f"ternc: can't open {path}", file=sys.stderr)
        return 66
    try:
        gen, csrc, errors = compile_source(path, opts)
    except CompileError as ex:
        errors = [(ex.file or path, ex.line, ex.msg)]
    except targets.TargetError as ex:
        print(f"ternc: {ex}", file=sys.stderr)
        return 1
    if errors:
        for file, line, msg in errors:
            shown = os.path.relpath(file) if not os.path.relpath(file).startswith('..') else file
            print(f"{shown}:{line}: error: {msg}", file=sys.stderr)
        print(f"{len(errors)} error(s); not compiled.", file=sys.stderr)
        return 1
    if cmd == 'check':
        print(f"{path}: ok")
        return 0
    if cmd == 'emit':
        print(csrc)
        return 0
    if opts.kind != 'exe' and cmd == 'run':
        print("ternc: a library can't be run; use `ternc build --lib`", file=sys.stderr)
        return 64
    if cmd == 'run':
        binary = opts.out or os.path.join(tempfile.mkdtemp(prefix='tern'), 'prog' + opts.target.exe_ext)
    else:
        binary = opts.out or default_output(opts, path)
    try:
        if not build(gen, csrc, opts, binary):
            return 1
        if cmd == 'build':
            return 0
        return opts.target.run(binary, opts.run_args)
    except targets.TargetError as ex:
        print(f"ternc: {ex}", file=sys.stderr)
        return 1
