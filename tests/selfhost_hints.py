#!/usr/bin/env python3
"""Checks selfhost/hints.tn against compiler/hints.py: the same hint (or none) for every error.

  python3 tests/selfhost_hints.py            build selfhost/hints_main.tn and compare
  python3 tests/selfhost_hints.py --update   first regenerate the tables at the end of hints.tn

Compared, in-process against hints.hint() (None there = "" in Tern):
  - every error of every tests/hints.py case, tests/reject/*.tn program, and docs ```tern error block
  - fuzz: each LINE_HABITS message with every line of every .tn file in the repository
  - fuzz: unknown function/variable/type for each table key and for misspellings of the
    names in repository files (difflib's close matches), and `T has no field` the same way
It also checks the generated tables in hints.tn are current and that every LINE_HABITS
pattern has a matcher there.
"""
import glob
import os
import random
import re
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, ROOT)
sys.path.insert(0, os.path.join(ROOT, 'tests'))

from compiler import hints                          # noqa: E402
from compiler.driver import compile_source          # noqa: E402
from compiler.errors import CompileError            # noqa: E402
from compiler.types import BUILTINS, STR_FNS        # noqa: E402

HINTS_TN = os.path.join(ROOT, 'selfhost', 'hints.tn')
MARKER = '# ---------------------------------------------------------------- tables (generated from compiler/hints.py'
RS, US = chr(30), chr(31)
HABIT_MSGS = ["expected `=`, found end of line", "unexpected `{`",
              "expected `fn`, `struct`, `enum`, `const`, or `extern` at the top level"]


def q(s):
    return '"' + s.replace('\\', '\\\\').replace('"', '\\"').replace('\n', '\\n').replace('\t', '\\t') + '"'


def tables():
    """The Tern source for the tables at the end of hints.tn."""
    out = [MARKER + '; python3 tests/selfhost_hints.py --update)', '']
    for name, tbl in (('functions', hints.FUNCTIONS), ('variables', hints.VARIABLES), ('types', hints.TYPES)):
        items = [f"{q(k)}: {q(v)}" for k, v in tbl.items()]
        out.append(f"fn _{name}() {{str: str}}:")
        out.append("    return {" + (",\n            ".join(items)) + "}")
        out.append('')
    out += ['struct Habit:', '    pat: str', '    text: str', '    raw: bool           # RAW_LINE: matched against the whole line',
            '', 'fn _global_pat() str:', f"    return {q(hints.GLOBAL)}", '',
            'fn _habits() [Habit]:          # LINE_HABITS, in order']
    habits = [f"Habit({q(p)}, {q(t)}, {'true' if p in hints.RAW_LINE else 'false'})" for p, t in hints.LINE_HABITS]
    out.append("    return [" + ",\n            ".join(habits) + "]")
    out.append('')
    names = sorted(n for n in set(BUILTINS) | set(STR_FNS) if '.' not in n)
    out.append('fn _builtin_names() [str]:     # compiler/types.py BUILTINS and STR_FNS without a dot')
    out.append("    return [" + ", ".join(q(n) for n in names) + "]")
    return '\n'.join(out) + '\n'


def current_tables():
    text = open(HINTS_TN).read()
    i = text.find(MARKER)
    return text, (text[i:] if i >= 0 else None), i


def py_hint(msg, line, source, lineno):
    try:
        h = hints.hint(msg, line, source, lineno)
    except IndexError:                  # a line number past the end: the driver shows no hint then
        h = None
    except Exception as ex:
        print(f"note: hints.hint raised {ex!r} on {msg!r}")
        h = None
    if h == '':
        print(f"note: hints.hint returned '' (not None) for {msg!r}")
    return h or ''


def errors_of(path):
    """(msg, line text, source) for each error of one program, as driver.report_errors sees them."""
    try:
        _, _, errors = compile_source(path)
    except CompileError as ex:
        errors = [(ex.file or path, ex.line, ex.msg)]
    out = []
    for file, line, msg in errors or []:
        if file in (None, '?'):
            file = path
        try:
            source = open(file).read()
        except OSError:
            source = ''
        lines = source.split('\n')
        text = lines[line - 1] if 0 < line <= len(lines) else ''
        out.append((msg, text, source, line))
    return out


def program_records(tmp):
    import hints as hint_cases          # tests/hints.py
    recs = []
    for n, (src, _) in enumerate(hint_cases.CASES):
        path = os.path.join(tmp, f"case{n}.tn")
        with open(path, 'w') as fh:
            fh.write(src)
        recs += errors_of(path)
    ncases = len(recs)
    for path in sorted(glob.glob(os.path.join(ROOT, 'tests', 'reject', '*.tn'))):
        recs += errors_of(path)
    nreject = len(recs) - ncases
    blocks = 0
    for md in sorted(glob.glob(os.path.join(ROOT, 'docs', '**', '*.md'), recursive=True)):
        for n, m in enumerate(re.finditer(r'```tern error\n(.*?)```', open(md).read(), re.S)):
            path = os.path.join(tmp, f"doc_{os.path.basename(md)}_{n}.tn")
            with open(path, 'w') as fh:
                fh.write(m.group(1))
            recs += errors_of(path)
            blocks += 1
    return recs, (len(hint_cases.CASES), ncases, nreject, blocks, len(recs) - ncases - nreject)


def tn_files():
    return sorted(f for f in glob.glob(os.path.join(ROOT, '**', '*.tn'), recursive=True) if '/target/' not in f)


def habit_records():
    recs = []
    for f in tn_files():
        for line in open(f).read().split('\n'):
            for msg in HABIT_MSGS:
                recs.append((msg, line, '', 0))
    return recs


def misspell(rng, w):
    i = rng.randrange(len(w))
    op = rng.randrange(3)
    if op == 0 and len(w) > 1:
        return w[:i] + w[i + 1:]
    if op == 1:
        return w[:i] + rng.choice('aeiouxyz_') + w[i:]
    return w[:i] + rng.choice('abcdefghijklmnopqrstuvwxyz') + w[i + 1:]


def name_records():
    recs = []
    for kind, tbl in (('function', hints.FUNCTIONS), ('variable', hints.VARIABLES), ('type', hints.TYPES)):
        for k in tbl:
            recs.append((f"unknown {kind} `{k}`", f"    x = {k}(1)", '', 0))
            recs.append((f"unknown {kind} `mod.{k}`", f"    x = mod.{k}(1)", '', 0))
    rng = random.Random(7)
    for f in tn_files():
        source = open(f).read()
        names = sorted(set(re.findall(r'\b[A-Za-z_]\w*\b', source)))
        nlines = source.count('\n') + 1
        for w in rng.sample(names, min(12, len(names))):
            bad = misspell(rng, w)
            recs.append((f"unknown function `{bad.capitalize()}`", f"    y = {bad.capitalize()}(1)", source, 0))
            recs.append((f"unknown variable `{bad}`", f"    y = {bad}", source, rng.randint(0, nlines + 2)))
            recs.append((f"unknown function `{bad}`", f"    y = x.{bad}(1)", source, rng.randint(0, nlines + 2)))
            recs.append((f"unknown type `{bad.capitalize()}`", f"fn f(a: {bad.capitalize()}):", source, rng.randint(0, nlines + 2)))
            recs.append((f"Point has no field `{bad}`", f"    y = p.{bad}", source, rng.randint(0, nlines + 2)))
            recs.append((f"can't modify `{w}` while looping over it", f"    {w}.push(1)", source, rng.randint(0, nlines + 2)))
            recs.append((f"`{w}` was handed to a `take` parameter earlier", "", source, rng.randint(0, nlines + 2)))
            recs.append((f"`{w}` takes 2 argument(s), got 1", f"    y = math.{w}(1)", source, rng.randint(0, nlines + 2)))
    return recs


TOKENS = ["for", "fn", "if", "else", "elif", "in", "range", "enumerate", "items", "print", "end", "sep", "file",
          "not", "is", "lambda", "return", "struct", "class", "def", "func", "parallel", "do", "import", "use",
          "package", "spawn", "go", "self", "&self", "&mut self", "mut", "let", "x", "xs", "m", "k", "v", "i",
          "int", "str", "float", "bool", "list", "Vec", "Option", "Optional", "0x1f", "0b1", "1e5", "1.5e-3",
          "12", "0", "(", ")", "[", "]", "[]", "{", "}", "<", ">", "<>", "=", "==", "===", "!==", ":=", ":", ",",
          ".", "!", "!=", "?", "|", "||", "&&", "//", "**", "++", "--", ";", "'", '"', '"""', 'f"', "`", "#",
          "\\", " ", " ", " ", "  ", "\t", "\r", "\u00e9", "\u2192", "\u00a0", "\u2003", "\u0301", "_",
          "a1", "println", "vec!", "push(", ".push(", "copy", "math", "math.sqrt(", "keys", "to_int", "get",
          "int(", "mod.x", "try", "switch", "case", "async", "await", "else if", "=>", "::", "+=", "-=", "*"]


TEMPLATES = ["    do:", "do :", "import math", "  import  math2", "for k, v in m:", "for i,xin xs :", "for x in xs:",
             "m = {}", "m: {str: int} = {}", "xs.push(x)", "xs.push( xs )", "push(ys[0].a, x)", "    x += 1",
             "\tx = 1", "    mod.x = 2", "    modax -= 1", "fn f(x: int) int:", "fn main():", "    xs = [1]",
             "fn main() {", "if x {  ", "struct Point {", "enum Color:", "struct Pt:", "    }"]


def random_line(rng):
    n = rng.randint(1, 12)
    parts = [rng.choice(TOKENS) for _ in range(n)]
    sep = rng.choice(['', ' ', ''])
    line = sep.join(parts)
    if rng.random() < 0.3:
        line = rng.choice(['    ', '  ', '\t', ' ']) + line
    return line


SEEDS = ["interface Shape {", "  type Id = int", "for i in range(3):", "for i, x in enumerate(xs):",
         "for k, v in m.items():", "struct P {", "fn f() (int, int):", "fn area(self) float:", "fn f(&mut self):",
         "parallel for x in xs:", "parallel for i in 0..n:", "v, ok = m[k]", "a, b := m[k]", 'print(f"{x:.2f}")',
         'print("a", end="")', "xs.map(fn(x): x)", "fn f(a int, b [int]) int:", "x: int", "return a, b",
         "if x > 0 { ", "} else {", "y = 2 if x > 0 else 3", "z = c ? a : b", "[x for x in xs]", "|a, b| a + b",
         "println!(\"hi\")", "x = 0xff + 1e6", "if x is not None:", "if k not in m:", "fn first<T>(xs: []T) T:",
         "LIMIT: int = 5", "LIMIT = 5", "import std.math", "#include <stdio.h>", "x === y", "s = `a`",
         "print(sep = 1)", "f = fn(x: int): x", "x = 'a'", 's = """a"""', "\tx = 1", "go work()", "else if x:"]


def mutate(rng, line):
    alphabet = " \t()[]{}<>:,.=!?|&/*+-;'\"`#\\_aefinorstx019\u00e9\u2192\u00a0"
    for _ in range(rng.randint(1, 3)):
        i = rng.randint(0, len(line))
        op = rng.randrange(3)
        if op == 0 and line:
            line = line[:i] + line[i + 1:]
        elif op == 1:
            line = line[:i] + rng.choice(alphabet) + line[i:]
        elif line:
            line = line[:i] + rng.choice(alphabet) + line[i + 1:]
    return line


def seed_lines(count, seed):
    import hints as hint_cases
    seeds = SEEDS + [l for src, _ in hint_cases.CASES for l in src.split('\n') if l.strip()]
    rng = random.Random(seed)
    return seeds + [mutate(rng, rng.choice(seeds)) for _ in range(count)]


def random_lines(count, seed):
    rng = random.Random(seed)
    return [random_line(rng) for _ in range(count)]


def fuzz_records():
    """Random lines and sources for every message kind hint() looks at."""
    rng = random.Random(11)
    recs = []
    msgs_line = HABIT_MSGS + ["unexpected indentation", "int() needs a float", "`not` needs a bool",
                              "named arguments are only for building structs", "expected an expression",
                              "can't read `x` in an f-string: x:2"]
    for line in random_lines(20000, 3) + seed_lines(20000, 4):
        recs.append((rng.choice(msgs_line), line, '', 0))
    for _ in range(6000):
        source = '\n'.join(rng.choice(TEMPLATES) if rng.random() < 0.5 else random_line(rng)
                           for _ in range(rng.randint(1, 8)))
        line = random_line(rng)
        v = rng.choice(['x', 'xs', 'm', 'k', 'i', 'mod.x'])
        w = v.split('.')[-1]
        msg = rng.choice([f"can't modify `{w}` while looping over it", f"`{w}` was handed to a `take` parameter earlier",
                          f"`{w}` is handed over inside this loop", f"`{rng.choice(['to_int', 'to_float', 'get', 'x', 'sqrt'])}` "
                          f"takes {rng.choice(['1', '2', '3'])} argument(s), got {rng.choice(['1', '2', '3'])}",
                          f"unknown variable `{v}`", f"unknown function `{v}`", f"unknown type `{v}`",
                          f"{rng.choice(['[int]', 'str', 'P', '{str:int}'])} has no field `{w}`",
                          f"`{rng.choice(['==', '!='])}` only compares int, float, bool, or str (not {line})",
                          f"`{rng.choice('+-*/%')}` with mismatched types {rng.choice(['int and float', 'str and int', 'int and str', 'float and int'])}",
                          f"can't modify parameter `{w}`", f"`{w}` is a builtin and can't be redefined"]
                         + msgs_line)
        recs.append((msg, line, source, rng.randint(0, source.count('\n') + 3)))
    return recs


def habit_matches_py(line):
    code = hints._code_part(line)
    return ''.join('1' if re.search(p, line if p in hints.RAW_LINE else code) else '0' for p, _ in hints.LINE_HABITS)


def compare_habits(binary, lines, tmp):
    """Each LINE_HABITS pattern on its own (hint() only shows the first that matches)."""
    assert not any(RS in l for l in lines)
    inp, out = os.path.join(tmp, 'lines.txt'), os.path.join(tmp, 'matches.txt')
    with open(inp, 'w') as fh:
        fh.write(RS.join(lines))
    subprocess.run([binary, '--habits', inp, out], check=True)
    got = open(out).read().split(RS)
    failed, per = 0, [0] * len(hints.LINE_HABITS)
    for line, g in zip(lines, got):
        want = habit_matches_py(line)
        for k, c in enumerate(want):
            per[k] += c == '1'
        if want != g:
            failed += 1
            if failed <= 10:
                bad = [hints.LINE_HABITS[k][0] for k in range(len(want)) if k >= len(g) or want[k] != g[k]]
                print(f"MISMATCH (habit patterns) line={line!r}: {bad}")
    never = [hints.LINE_HABITS[k][0] for k in range(len(per)) if per[k] == 0]
    print(f"habit patterns: {len(lines) - failed}/{len(lines)} lines identical on all {len(per)} patterns"
          + (f" (never matched: {never})" if never else ''))
    return failed + (len(got) != len(lines))


def run_tern(binary, recs, tmp):
    for r in recs:
        assert RS not in ''.join(r[:3]) and US not in ''.join(r[:3]), r
    inp, out = os.path.join(tmp, 'in.txt'), os.path.join(tmp, 'out.txt')
    with open(inp, 'w') as fh:
        fh.write(RS.join(US.join(r[:3] + (str(r[3]),)) for r in recs))
    subprocess.run([binary, ROOT, inp, out], check=True)
    got = open(out).read().split(RS)
    return got if recs else []


def compare(label, recs, binary, tmp):
    got = run_tern(binary, recs, tmp)
    failed = 0
    if len(got) != len(recs):
        print(f"{label}: tern returned {len(got)} results for {len(recs)} records")
        return 1
    for (msg, line, source, lineno), g in zip(recs, got):
        want = py_hint(msg, line, source, lineno)
        if want != g:
            failed += 1
            if failed <= 10:
                print(f"MISMATCH ({label}) msg={msg!r} line={line!r}\n  python={want!r}\n  tern  ={g!r}")
    print(f"{label}: {len(recs) - failed}/{len(recs)} identical ({sum(1 for g in got if g)} with a hint, "
          f"{len(set(got)) - ('' in got)} different hints)")
    return failed


def main():
    if '--update' in sys.argv[1:]:
        text, _, i = current_tables()
        with open(HINTS_TN, 'w') as fh:
            fh.write((text[:i] if i >= 0 else text + '\n') + tables())
    failed = 0
    _, tbl, _ = current_tables()
    if tbl != tables():
        print("hints.tn tables are out of date with compiler/hints.py: run python3 tests/selfhost_hints.py --update")
        failed += 1
    tmp = tempfile.mkdtemp(prefix='ternhints')
    binary = os.path.join(tmp, 'hints_main')
    subprocess.run([sys.executable, os.path.join(ROOT, 'ternc.py'), 'build',
                    os.path.join(ROOT, 'selfhost', 'hints_main.tn'), '-o', binary], check=True)
    unknown = subprocess.run([binary, '--unknown'], capture_output=True, text=True).stdout.split('\n')
    for p in [p for p in unknown if p]:
        print(f"no matcher in hints.tn for LINE_HABITS pattern {p!r}")
        failed += 1
    recs, (ncases, ncase_errs, nreject, ndocs, ndoc_errs) = program_records(tmp)
    print(f"programs: {ncases} hint cases ({ncase_errs} errors), tests/reject ({nreject} errors), "
          f"{ndocs} doc error blocks ({ndoc_errs} errors)")
    failed += compare('program errors', recs, binary, tmp)
    failed += compare('habit fuzz', habit_records(), binary, tmp)
    failed += compare('name fuzz', name_records(), binary, tmp)
    failed += compare('random fuzz', fuzz_records(), binary, tmp)
    lines = [l for f in tn_files() for l in open(f).read().split('\n')] + random_lines(30000, 5) + seed_lines(30000, 9)
    failed += compare_habits(binary, lines, tmp)
    print('ok' if not failed else f"{failed} failure(s)")
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
