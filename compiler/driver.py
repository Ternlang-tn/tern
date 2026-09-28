# Part of ternc, the Tern compiler. See compiler/__init__.py for the layout.
import json
import os
import platform
import re
import shutil
import subprocess
import sys
import tempfile

from .checker import Checker
from .codegen import CGen
from .errors import CompileError
from .modules import load_program
from . import hints, targets, tools

VERSION = '0.1.0'
UNWIND = False           # turned on once the unwind-cleanup codegen lands (RUNTIME)

USAGE = """tern: the Tern compiler. Tern -> C -> native code (clang).

    tern prog.tn [args]              compile and run
    tern run   prog.tn [-- args]     compile and run
    tern build prog.tn [-o prog]     compile to a binary
    tern check prog.tn               only type/safety check
    tern emit  prog.tn               print generated C
    tern test  [files or dirs]       run the test_* functions in *_test.tn files
    tern fmt   [--check] [paths]     format .tn files (paths default to the current directory)
    tern get   [name url@tag]        fetch the packages in tern.mod into deps/
    tern lsp                         language server (for editors), on stdin/stdout
    tern guide [topic]               print the language reference (docs/reference.md),
                                     or only the sections matching topic (e.g. strings)
    tern version                     print the version and where the runtime is

    --json          with check/run/build: report compile errors as JSON on stdout
    -o out          output file         -- args     arguments for `run`
    -l lib, -L dir  link a C library    -I dir      C header search path
    -g, --debug     debug build (-g -O0, #line directives); keeps the C next to the output
    --native        tune for this machine's CPU (default: a portable baseline)
    --no-cache      don't use the build cache (~/.cache/tern)
    --portable      heap found through thread-local storage (any thread can run Tern code)
    --lib           build a static library (libx.a) and a C header (x.h) of its `export fn`s
    --shared        build a shared library (.dylib / .so) and a C header
    --target t      native (default), wasm, wasm-threads, macos-x86_64, linux, linux-x86_64,
                    linux-static, ios, ios-sim, android (on wasm, --lib builds a .wasm module
                    + a JavaScript loader .mjs)
    --filter text   with test: only the tests whose name contains text
    -v              with test: show the output of passing tests too"""

COMMANDS = ['run', 'build', 'check', 'emit', 'test', 'fmt', 'get', 'lsp', 'guide', 'version', 'help']
VALUE_FLAGS = ['-o', '-l', '-L', '-I', '--target', '--filter']
BOOL_FLAGS = ['--json', '--portable', '--lib', '--shared', '--native', '-g', '--debug', '--no-cache',
              '-v', '--help', '--version']


class UsageError(Exception):
    pass


def edit_distance(a, b):
    prev = list(range(len(b) + 1))
    for i, ca in enumerate(a, 1):
        cur = [i]
        for j, cb in enumerate(b, 1):
            cur.append(min(prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + (ca != cb)))
        prev = cur
    return prev[-1]


def did_you_mean(word, choices):
    """`; did you mean `x`?` for the closest choice within 2 edits (1 for short words), else ''"""
    best = min(choices, key=lambda c: edit_distance(word, c))
    limit = 1 if len(word) <= 3 else 2
    return f"; did you mean `{best}`?" if edit_distance(word, best) <= limit else ''


def unknown_flag(a):
    return UsageError(f"unknown flag `{a}`{did_you_mean(a, VALUE_FLAGS + BOOL_FLAGS)}")


# ============================================================== driver

class Options:
    def __init__(self):
        self.out = None
        self.libs, self.lib_dirs, self.inc_dirs = [], [], []   # -l / -L / -I
        self.run_args = []                                     # after `--`
        self.portable = False
        self.kind = 'exe'                                      # exe | lib (static) | shared
        self.target = targets.get('native')
        self.as_json = False
        self.debug = False                                     # -g: #line directives, -g -O0
        self.native = False                                    # --native: -mcpu/-march=native
        self.cache = True
        self.filter = ''                                       # test --filter
        self.verbose = False                                   # test -v


def parse_args(argv):
    """ternc <cmd> <file.tn> [flags] [-- program args] -> (positional arguments, Options).
    Raises UsageError for an unknown flag or a flag without its value."""
    o = Options()
    rest = []
    i = 0
    while i < len(argv):
        a = argv[i]
        i += 1
        if a == '--':
            o.run_args = argv[i:]
            break
        name, eq, val = a.partition('=') if a.startswith('--') else (a, '', '')
        if name in ('--target', '--filter') or a in ('-o', '-l', '-L', '-I'):
            if not eq:
                if i >= len(argv):
                    raise UsageError(f"{a} needs a value")
                val = argv[i]
                i += 1
        elif a[:2] in ('-l', '-L', '-I') and len(a) > 2:
            name, val = a[:2], a[2:]
        elif a.startswith('-') and a != '-':
            if a not in BOOL_FLAGS:
                raise unknown_flag(a)
        else:
            rest.append(a)
            continue
        set_flag(o, name, val)
    return rest, o


def set_flag(o, name, val):
    if name == '--target':
        try:
            o.target = targets.get(val)
        except targets.TargetError as ex:
            raise UsageError(str(ex))
    elif name == '-o':
        o.out = val
    elif name in ('-l', '-L', '-I'):
        {'-l': o.libs, '-L': o.lib_dirs, '-I': o.inc_dirs}[name].append(val)
    elif name == '--filter':
        o.filter = val
    elif name in ('--lib', '--shared'):
        o.kind = name[2:]
    elif name in ('-g', '--debug'):
        o.debug = True
    else:
        attr = {'--json': 'as_json', '--portable': 'portable', '--native': 'native', '-v': 'verbose'}.get(name)
        if attr:
            setattr(o, attr, True)
        elif name == '--no-cache':
            o.cache = False


FEATURE_NAMES = {'sqlite': '`import db` (SQLite)', 'http': '`http.serve` (the web server)',
                 'async': '`import task` / `import net` / `import web` (tasks and sockets)'}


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
    gen.handle_types = checker.handle_types
    gen.lib = opts.kind != 'exe'        # a library runs on its host's threads: always portable
    gen.modes += opts.target.modes()
    if (opts.portable or gen.lib) and 'TERN_PORTABLE' not in gen.modes:
        gen.modes.append('TERN_PORTABLE')
    if opts.debug:
        gen.modes.append('TERN_DEBUG')              # the emitter adds #line directives
    csrc = gen.program()
    t = opts.target
    for feature, used in (('sqlite', gen.uses_sqlite), ('http', gen.uses_http), ('async', gen.uses_async)):
        if used and feature not in t.features:
            errors.append((path, 1, f"{FEATURE_NAMES[feature]} is not available on {t.name}"))
    return gen, csrc, errors


def build(gen, csrc, opts, out):
    """Compile the generated C (plus any C sources from `extern` blocks) for the target:
    an executable, a static library (+ header), or a shared library (+ header).
    On wasm, a library is a .wasm module plus a JavaScript loader (.mjs) and types (.d.ts).
    Unchanged builds come from the build cache (tools.py)."""
    t = opts.target
    if os.path.dirname(out):
        os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    tmpdir = tempfile.mkdtemp(prefix='tern')
    cfile = out + '.tern.c' if opts.debug else os.path.join(tmpdir, 'prog.c')
    sources, incs, links = gen.c_build_inputs()
    cc = t.cc()
    if not tools.have_cc(cc):
        print(f"tern: the C compiler `{cc[0]}` isn't installed" +
              ("; on macOS run `xcode-select --install`" if sys.platform == 'darwin' else "; install clang"),
              file=sys.stderr)
        return False
    opt = ['-g', '-O0'] if opts.debug else ['-O3']
    cflags = opt + arch_flags(opts) + ['-std=gnu11', '-w'] + \
        [f"-I{d}" for d in incs + opts.inc_dirs]
    ldflags = [f"-L{d}" for d in opts.lib_dirs] + links + [f"-l{l}" for l in opts.libs] + t.libs(gen.uses_sqlite, opts.kind)
    if UNWIND and not t.name.startswith('wasm'):
        cflags += ['-fexceptions', '-DTERN_UNWIND']        # runtime errors unwind through cleanups
    if getattr(gen, 'std_mods', None) is not None:
        from .stdlib_fns import build_flags
        xc, xl = build_flags(gen.std_mods, t.name)
        cflags += xc
        ldflags += xl
    key = None
    if opts.cache and not opts.debug:
        key = tools.cache_key(csrc, [t.name, opts.kind] + cc + cflags + ldflags, sources,
                              incs + opts.inc_dirs, opts.lib_dirs)
    if not (key and tools.cache_fetch(key, out)):
        with open(cfile, 'w') as fh:
            fh.write(debug_lines(csrc, cfile) if opts.debug else csrc)
        if not compile_c(gen, opts, cc, cflags, ldflags, cfile, sources, tmpdir, out):
            return False
        if key:
            tools.cache_store(key, out)
    if t.name.startswith('wasm') and opts.kind != 'exe':
        from . import jsgen
        jsgen.write_loader(gen, out)
    elif opts.kind != 'exe':
        write_header(gen, out, ldflags)
    return True


def debug_lines(csrc, cfile):
    """Repeat each #line directive before every C line of its statement (a statement can be
    several C lines, and each would otherwise count as the next .tn line), and point the
    lines after a function's closing brace back at the C file."""
    out, cur = [], None
    for line in csrc.split('\n'):
        if line.startswith('#line '):
            cur = line
            continue
        if cur is None:
            out.append(line)
            continue
        out += [cur, line]
        if line == '}':
            cur = None
            out.append(f'#line {len(out) + 2} "{cfile}"')
    return '\n'.join(out)


def arch_flags(opts):
    """Native builds default to a baseline CPU, so binaries run on other machines of the same
    kind; --native tunes for this one."""
    t = opts.target
    if t.name != 'native':
        return t.cflags(opts.kind)
    arm = platform.machine() in ('arm64', 'aarch64')
    if opts.native:
        return ['-mcpu=native'] if arm else ['-march=native']
    if arm:
        return ['-mcpu=apple-m1'] if sys.platform == 'darwin' else ['-march=armv8.2-a']
    return ['-march=x86-64-v2']


def compile_c(gen, opts, cc, cflags, ldflags, cfile, sources, tmpdir, out):
    t = opts.target
    if t.name.startswith('wasm') and opts.kind != 'exe':
        return run_cc(cc + cflags + [cfile] + sources + ['-o', out] + ldflags, cfile)
    if opts.kind == 'lib':
        objs = []
        for n, src in enumerate([cfile] + sources):
            obj = os.path.join(tmpdir, f"o{n}.o")
            if not run_cc(cc + cflags + ['-fvisibility=hidden', '-c', src, '-o', obj], cfile):
                return False
            objs.append(obj)
        if os.path.exists(out):
            os.remove(out)
        return subprocess.run(t.ar() + ['rcs', out] + objs).returncode == 0
    if opts.kind == 'shared':
        return run_cc(cc + cflags + ['-fPIC', '-shared', '-fvisibility=hidden', cfile] + sources +
                      ['-o', out] + ldflags, cfile)
    return run_cc(cc + cflags + [cfile] + sources + ['-o', out] + ldflags, cfile)


def run_cc(cmd, cfile):
    if subprocess.run(cmd).returncode != 0:
        print(f"tern: the C compiler failed (a bug in tern, or in C code from an `extern` block); "
              f"the generated C is at {cfile}", file=sys.stderr)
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
    if t.name.startswith('wasm'):
        return stem + '.wasm'
    return f"lib{stem}" + ('.a' if opts.kind == 'lib' else t.shared_ext())


def report_errors(errors, path, as_json):
    """file:line: error: message, each followed by a `hint:` line when hints.py recognizes the
    mistake (usually a habit from another language); or all of it as JSON on stdout."""
    sources = {}
    items = []
    for file, line, msg in errors:
        if file in (None, '?'):
            file = path
        if file not in sources:
            try:
                sources[file] = open(file).read()
            except OSError:
                sources[file] = ''
        lines = sources[file].split('\n')
        text = lines[line - 1] if 0 < line <= len(lines) else ''
        try:
            h = hints.hint(msg, text, sources[file], line)
        except Exception:           # a hint must never hide the error itself
            h = None
        shown = os.path.relpath(file) if not os.path.relpath(file).startswith('..') else file
        items.append({'file': shown, 'line': line, 'message': msg, 'hint': h, 'source': text.strip()})
    if as_json:
        print(json.dumps({'ok': False, 'errors': items}, indent=1))
        return
    for it in items:
        print(f"{it['file']}:{it['line']}: error: {it['message']}", file=sys.stderr)
        if it['hint']:
            print(f"{it['file']}:{it['line']}: hint: {it['hint']}", file=sys.stderr)
    print(f"{len(items)} error(s); not compiled.", file=sys.stderr)


def guide(topics):
    """Print docs/reference.md, or just the `## ` sections whose heading or text mentions a topic."""
    ref = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'docs', 'reference.md')
    text = open(ref).read()
    if not topics:
        print(text)
        return 0
    sections = re.split(r'(?m)^(?=## )', text)
    want = [t.lower() for t in topics]
    by_title = [s for s in sections[1:] if any(w in s.split('\n', 1)[0].lower() for w in want)]
    picked = by_title or [s for s in sections[1:] if all(w in s.lower() for w in want)]
    if not picked:
        titles = '\n'.join('  ' + s.split('\n', 1)[0][3:] for s in sections[1:])
        print(f"no section mentions {' '.join(topics)}; the sections are:\n{titles}", file=sys.stderr)
        return 1
    print('\n'.join(s.rstrip() + '\n' for s in picked))
    return 0


ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def main(argv):
    if len(argv) >= 2 and argv[0] == 'tokens':       # token dump (compared with the self-hosted lexer)
        from .lexer import lex
        for t in lex(open(argv[1]).read(), argv[1]):
            val = '_' if t.val is None else repr(t.val) if isinstance(t.val, float) else str(t.val)
            val = val.replace('\\', '\\\\').replace('\n', '\\n').replace('\t', '\\t').replace('\r', '\\r')
            print(t.line, t.kind, val)
        return 0
    if not argv:
        print(USAGE.strip(), file=sys.stderr)
        return 64
    if argv[0] in ('help', '-h', '--help'):
        print(USAGE.strip())
        return 0
    if argv[0] in ('version', '--version'):
        print(f"tern {VERSION}\nroot: {ROOT}")
        return 0
    if not os.path.isfile(os.path.join(ROOT, 'runtime', 'tern_rt.h')):
        print(f"tern: can't find the Tern runtime (runtime/tern_rt.h) under {ROOT}; "
              "set TERN_ROOT to a Tern checkout", file=sys.stderr)
        return 1
    if argv[0].endswith('.tn'):                      # `tern prog.tn a b`: run, the rest are its args
        argv = ['run', argv[0], '--'] + argv[1:]
    cmd = argv[0]
    if cmd not in COMMANDS:
        print(f"tern: unknown command `{cmd}`{did_you_mean(cmd, COMMANDS)} (`tern help` lists them)",
              file=sys.stderr)
        return 1
    if cmd == 'guide':
        return guide(argv[1:])
    if cmd in ('fmt', 'lsp'):
        return run_tool(cmd, argv[1:])
    if cmd == 'get':
        return tools.get(argv[1:])
    try:
        rest, opts = parse_args(argv[1:])
    except UsageError as ex:
        print(f"tern: {ex}", file=sys.stderr)
        return 1
    if cmd == 'test':
        return tools.run_tests(sys.modules[__name__], rest, opts)
    path = rest[0] if rest else None
    if path is None:
        print(USAGE.strip(), file=sys.stderr)
        return 64
    if len(rest) > 1:
        print(f"tern: one file at a time (got {' '.join(rest)}); program arguments go after `--`",
              file=sys.stderr)
        return 1
    if not os.path.isfile(path):
        print(f"tern: can't open {path}", file=sys.stderr)
        return 66
    return compile_and_go(cmd, path, opts)


def compile_and_go(cmd, path, opts):
    try:
        gen, csrc, errors = compile_source(path, opts)
    except CompileError as ex:
        errors = [(ex.file or path, ex.line, ex.msg)]
    except targets.TargetError as ex:
        print(f"tern: {ex}", file=sys.stderr)
        return 1
    if errors:
        report_errors(errors, path, opts.as_json)
        return 1
    if cmd == 'check':
        print(json.dumps({'ok': True, 'file': path}) if opts.as_json else f"{path}: ok")
        return 0
    if cmd == 'emit':
        print(csrc)
        return 0
    if opts.kind != 'exe' and cmd == 'run':
        print("tern: a library can't be run; use `tern build --lib`", file=sys.stderr)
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
        print(f"tern: {ex}", file=sys.stderr)
        return 1


def run_tool(cmd, args):
    """fmt and lsp are written in Tern (selfhost/fmt_source.tn, selfhost/lsp.tn): build the
    tool (the build cache makes that instant after the first time) and run it."""
    src = os.path.join(ROOT, 'selfhost', f"{cmd}_main.tn")
    gen, csrc, errors = compile_source(src, Options())
    if errors:
        report_errors(errors, src, False)
        return 1
    binary = os.path.join(tempfile.mkdtemp(prefix='tern'), cmd)
    if not build(gen, csrc, Options(), binary):
        return 1
    env = dict(os.environ, TERN_ROOT=ROOT)
    env.setdefault('TERN_LSP_CHECK', f"{sys.executable} {os.path.join(ROOT, 'ternc.py')} check --json")
    r = subprocess.run([binary] + args, env=env).returncode
    shutil.rmtree(os.path.dirname(binary), ignore_errors=True)
    return r
