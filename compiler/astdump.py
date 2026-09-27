# Part of ternc, the Tern compiler. See compiler/__init__.py for the layout.
"""Prints the parser's AST as S-expressions. selfhost/parser.tn prints the same format,
and tests/selfhost.py checks both agree on every .tn file (self-hosting, stage 2)."""
import sys

from .lexer import lex
from .parser import Parser


def q(s):
    return '"' + (s.replace('\\', '\\\\').replace('"', '\\"').replace('\n', '\\n').replace('\t', '\\t')
                  .replace('\r', '\\r').replace('\0', '\\0')) + '"'


def opt(x, f):
    return '-' if x is None else f(x)


def kws(kw):
    return '(kw' + ''.join(f" ({k} {expr(v)})" for k, v in kw.items()) + ')'


def exprs(xs):
    return '(' + ' '.join(expr(x) for x in xs) + ')'


def expr(e):
    k, L = e.kind, e.line
    if k == 'lit':
        if e.lk == 'str':
            text = q(e.v)
        elif e.lk == 'bool':
            text = 'true' if e.v else 'false'
        elif e.lk == 'ptr':
            text = 'null'
        else:
            text = repr(e.v) if e.lk == 'float' else str(e.v)
        return f"(lit {L} {e.lk} {text})"
    if k == 'fstr':
        return f"(fstr {L}" + ''.join(' ' + (q(p) if kind == 'lit' else expr(p)) for kind, p in e.parts) + ')'
    if k == 'name':
        return f"(name {L} {e.name})"
    if k == 'field':
        return f"(field {L} {expr(e.obj)} {e.name})"
    if k == 'index':
        return f"(index {L} {expr(e.obj)} {expr(e.idx)})"
    if k == 'slice':
        return f"(slice {L} {expr(e.obj)} {opt(e.lo, expr)} {opt(e.hi, expr)})"
    if k == 'method':
        return f"(method {L} {expr(e.obj)} {e.name} {exprs(e.args)} {kws(e.kw)})"
    if k == 'call':
        return f"(call {L} {e.fn} {exprs(e.args)} {kws(e.kw)})"
    if k == 'new':
        return f"(new {L} {e.struct} {exprs(e.pos)} {kws(e.fields)})"
    if k == 'bin':
        return f"(bin {L} {e.op} {expr(e.l)} {expr(e.r)})"
    if k in ('neg', 'not'):
        return f"({k} {L} {expr(e.e)})"
    if k == 'ref':
        return f"(ref {L} {expr(e.place)})"
    if k == 'array':
        return f"(array {L}" + ''.join(' ' + expr(x) for x in e.items) + ')'
    if k == 'map':
        return f"(map {L}" + ''.join(f" ({expr(a)} {expr(b)})" for a, b in e.items) + ')'
    if k == 'fill':
        return f"(fill {L} {expr(e.v)} {expr(e.n)})"
    if k == 'lambda':
        ps = ' '.join(f"(p {p.line} {p.name} {p.mode or '-'} {p.pty or '-'})" for p in e.params)
        return f"(lambda {L} ({ps}) {expr(e.body)})"
    if k == 'callv':
        return f"(callv {L} {expr(e.callee)} {exprs(e.args)})"
    raise ValueError(k)


def body(ss):
    return '(' + ' '.join(stmt(s) for s in ss) + ')'


def pattern(p):
    if p[0] == 'any':
        return f"(any {p[1]})"
    if p[0] == 'lit':
        return f"(plit {p[2]} {expr(p[1])})"
    _, name, qual, binds, line = p
    return f"(pvariant {line} {name} {qual or '-'} (" + ' '.join(binds) + '))'


def stmt(s):
    k, L = s.kind, s.line
    if k == 'decl':
        return f"(decl {L} {s.name} {s.annot or '-'} {expr(s.expr)})"
    if k == 'assign':
        return f"(assign {L} {expr(s.target)} {expr(s.expr)})"
    if k == 'exprstmt':
        return f"(expr {L} {expr(s.expr)})"
    if k == 'return':
        return f"(return {L} {opt(s.expr, expr)})"
    if k in ('break', 'continue', 'pass'):
        return f"({k} {L})"
    if k == 'if':
        return f"(if {L} {expr(s.cond)} {body(s.then)} {body(s.els)})"
    if k == 'while':
        return f"(while {L} {expr(s.cond)} {body(s.body)})"
    if k == 'for':
        return f"(for {L} {s.var} {expr(s.lo)} {expr(s.hi)} {body(s.body)})"
    if k == 'foreach':
        return f"(foreach {L} {s.var} {s.var2 or '-'} {expr(s.iter)} {body(s.body)})"
    if k == 'scope':
        tasks = []
        for t in s.tasks:
            if t.kind == 'spawnfor':
                tasks.append(f"(task spawnfor {t.line} {t.var} {expr(t.lo)} {expr(t.hi)} {body(t.body)})")
            else:
                tasks.append(f"(task spawn {t.line} - - - {body(t.body)})")
        return f"(parallel {L}" + ''.join(' ' + t for t in tasks) + ')'
    if k == 'do':
        return f"(do {L} {body(s.body)})"
    if k == 'match':
        return f"(match {L} {expr(s.subject)}" + ''.join(f" (arm {pattern(p)} {body(b)})" for p, b in s.arms) + ')'
    if k == 'fndecl':
        return f"(fndecl {L} {fn(s.fn)})"
    raise ValueError(k)


def fields(fs):
    return ' '.join(f"({f} {t})" for f, t in fs)


def dump(src):
    p = Parser(lex(src))
    structs, fns = p.program()
    out = []
    for line, mod, alias, names in p.imports:
        out.append(f"(import {line} {mod} {alias or '-'} (" + ' '.join(names or []) + '))')
    for st in structs.values():
        if st.kind == 'enum':
            out.append(f"(enum {st.line} {st.name}" + ''.join(f" ({v} {fields(fs)})" for v, fs in st.variants) + ')')
        else:
            out.append(f"(struct {st.line} {st.name} {fields(st.fields)})")
    for f in fns.values():
        out.append(fn(f))
    return '\n'.join(out) + '\n'


def fn(f):
    params = ' '.join(f"(p {p.line} {p.name} {p.mode} {p.pty})" for p in f.params)
    if True:
        if f.body is None:
            ext = f.extern
            return (f"(extern-fn {f.line} {f.name} {f.cname} {opt(ext.header, q)} ("
                    + ' '.join(q(x) for x in ext.sources) + ') (' + ' '.join(q(x) for x in ext.links)
                    + f") ({params}) {f.ret})")
        return f"(fn {f.line} {f.name} {'export' if getattr(f, 'export', False) else '-'} ({params}) {f.ret} {body(f.body)})"


if __name__ == '__main__':
    from .errors import CompileError
    try:
        text = dump(open(sys.argv[1]).read())
    except CompileError as ex:              # a program the parser rejects: exit 3 (a crash exits 1)
        print(f"{ex.line}: error: {ex.msg}")
        sys.exit(3)
    sys.stdout.write(text)
