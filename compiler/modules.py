# Part of ternc, the Tern compiler. See compiler/__init__.py for the layout.
import os

from .errors import CompileError
from .lexer import lex
from .parser import N, Parser
from .types import *  # noqa: F401,F403

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# ============================================================== modules
#
# Every file is a module; a directory of .tn files is one package. `import json`
# looks in std/ and then next to the main file. Internally every function and struct
# gets a qualified name ("json.encode", "http.Request"; the main program's own names
# stay plain), so the checker and code generator see one flat program.

STD = os.path.join(HERE, 'std')


class Module:
    def __init__(self, name, files):
        self.name, self.files = name, files
        self.prefix = '' if name == '' else name + '.'
        self.aliases = {}       # alias -> module name
        self.from_names = {}    # name -> qualified name
        self.structs, self.fns, self.consts = {}, {}, {}


def pkg_root(project_dir):
    """The nearest directory at or above the main file's that holds a `tern.mod`, or None."""
    d = project_dir
    while True:
        if os.path.exists(os.path.join(d, 'tern.mod')):
            return d
        up = os.path.dirname(d)
        if up == d:
            return None
        d = up


def find_module(name, project_dir, line, path):
    root = pkg_root(project_dir)
    bases = [STD, project_dir] + ([os.path.join(root, 'deps')] if root else [])
    for base in bases:
        f = os.path.join(base, name + '.tn')
        if os.path.isfile(f):
            return [f]
        d = os.path.join(base, name)
        if os.path.isdir(d):
            files = sorted(os.path.join(d, x) for x in os.listdir(d) if x.endswith('.tn'))
            if files:
                return files
    if root:
        raise CompileError(line, f"can't find module `{name}` (looked in std/, {project_dir}, and {root}/deps; "
                                 f"add it to tern.mod and run `tern get`)", path)
    raise CompileError(line, f"can't find module `{name}` (looked in std/ and {project_dir})", path)


def load_program(main_path):
    project_dir = os.path.dirname(os.path.abspath(main_path))
    modules, loading = {}, []

    def load(name, files):
        if name in modules:
            return modules[name]
        if name in loading:
            raise CompileError(1, f"import cycle: {' -> '.join(n or 'main' for n in loading + [name])}", files[0])
        loading.append(name)
        m = Module(name, files)
        imports = []
        for f in files:
            try:
                with open(f) as fh:
                    parser = Parser(lex(fh.read(), f))
                structs, fns = parser.program()
            except CompileError as ex:          # errors while reading a module name its file
                ex.file = ex.file or f
                raise
            for n, node in list(structs.items()) + list(fns.items()):
                if n in m.structs or n in m.fns or n in m.consts:
                    raise CompileError(node.line, f"`{n}` is defined twice in module `{name or 'main'}`", f)
                node.file, node.module = f, m
                ext = getattr(node, 'extern', None)
                if ext is not None and not getattr(ext, 'resolved', False):
                    # bundled C files and local headers are found next to the .tn file
                    here = os.path.dirname(os.path.abspath(f))
                    ext.sources = [os.path.join(here, s) for s in ext.sources]
                    ext.include_dir = here
                    ext.resolved = True
            for n, c in parser.consts.items():
                if n in m.structs or n in m.fns or n in m.consts or n in structs or n in fns:
                    raise CompileError(c.line, f"`{n}` is defined twice in module `{name or 'main'}`", f)
                c.file, c.module = f, m
            m.structs.update(structs)
            m.fns.update(fns)
            m.consts.update(parser.consts)
            imports += [(f,) + imp for imp in parser.imports]
        for f, line, mod, alias, names in imports:
            dep = load(mod, find_module(mod, project_dir, line, f))
            if alias:
                m.aliases[alias] = mod
            for n in names or []:
                if n.startswith('_'):
                    raise CompileError(line, f"`{n}` is private to module `{mod}`", f)
                if n not in dep.structs and n not in dep.fns and n not in dep.consts and f"{mod}.{n}" not in BUILTINS:
                    raise CompileError(line, f"module `{mod}` has no `{n}`", f)
                m.from_names[n] = f"{mod}.{n}"
        loading.pop()
        modules[name] = m
        return m

    load('', [main_path])
    structs, fns, consts = {}, {}, {}
    for m in modules.values():
        for n, node in m.consts.items():
            node.name = m.prefix + n
            consts[node.name] = node
        for n, node in m.structs.items():
            node.name = m.prefix + n
            structs[node.name] = node
        for n, node in m.fns.items():
            node.name = m.prefix + n
            fns[node.name] = node
    folded = {}
    for m in modules.values():                  # constants first: every use becomes its value
        for c in m.consts.values():
            Resolver(m, structs, fns, consts, folded).fold_const(c.name)
    for m in modules.values():
        Resolver(m, structs, fns, consts, folded).run()
    return structs, fns


class Resolver:
    """Rewrites names in one module to their qualified form."""

    def __init__(self, mod, structs, fns, consts=None, folded=None):
        self.m, self.structs, self.fns = mod, structs, fns
        self.consts = consts if consts is not None else {}
        self.folded = folded if folded is not None else {}     # const name -> (kind, value), or None while folding

    def err(self, node, msg):
        raise CompileError(node.line, msg, self.file)

    def qualify(self, name, node):
        m = self.m
        if '.' in name:
            alias, rest = name.split('.', 1)
            mod = m.aliases.get(alias)
            if mod is None:
                self.err(node, f"`{alias}` isn't an imported module (add `import {alias}`)")
            if rest.startswith('_'):
                self.err(node, f"`{rest}` is private to module `{mod}`")
            return f"{mod}.{rest}"
        q = m.prefix + name
        if q in self.structs or q in self.fns or q in self.consts:
            return q
        if m.prefix and q in BUILTINS:    # a std module calling its own runtime functions (web._header)
            return q
        if name in m.from_names:
            return m.from_names[name]
        return name

    def type(self, t, node):
        if t is None or t in PRIMS or t in ('void', '?'):
            return t
        if is_fn(t):
            modes, types, ret = fn_parts(t)
            return fn_type(modes, [self.type(x, node) for x in types], self.type(ret, node))
        if is_arr(t):
            return '[' + self.type(elem(t), node) + ']'
        if is_map(t):
            k, v = map_kv(t)
            return '{' + self.type(k, node) + ':' + self.type(v, node) + '}'
        if is_handle(t):
            k, inner = handle_parts(t)
            return k + '[' + self.type(inner, node) + ']'
        return self.qualify(t, node)

    def run(self):
        for st in self.m.structs.values():
            self.file = st.file
            st.fields = [(f, self.type(t, st)) for f, t in st.fields]
            if st.kind == 'enum':
                st.variants = [(v, [(f, self.type(t, st)) for f, t in fs]) for v, fs in st.variants]
        for f in self.m.fns.values():
            self.file = f.file
            for p in f.params:
                p.pty = self.type(p.pty, p)
            f.ret = self.type(f.ret, f)
            if f.body is not None:
                self.walk(f.body)

    def walk(self, x):
        if isinstance(x, list):
            for i, y in enumerate(x):
                x[i] = self.walk(y) if isinstance(y, N) else (self.walk(y) or y)
            return x
        if isinstance(x, tuple):          # e.g. match arms: (pattern, [statements])
            return tuple(self.walk(y) if isinstance(y, (N, list, tuple)) else y for y in x)
        if not isinstance(x, N):
            return x
        for k, v in list(x.__dict__.items()):
            if isinstance(v, N):
                setattr(x, k, self.walk(v))
            elif isinstance(v, list):
                self.walk(v)
            elif isinstance(v, dict):
                for kk, vv in v.items():
                    if isinstance(vv, N):
                        v[kk] = self.walk(vv)
        return self.node(x)

    def node(self, e):
        k = e.kind
        if k == 'decl' and self.qualify(e.name, e) in self.consts:
            e.const_clash = True
        if k == 'match':
            e.arms = [(self.const_pattern(pat), body) for pat, body in e.arms]
        if k == 'decl' and e.annot:
            e.annot = self.type(e.annot, e)
        elif k == 'param' and e.pty is not None:             # of a nested fn or a lambda
            e.pty = self.type(e.pty, e)
        elif k == 'fn':                                       # a nested fn
            e.ret = self.type(e.ret, e)
        elif k == 'name':
            q = self.qualify(e.name, e)
            if q in self.fns:
                e.fnq = q                    # a function used as a value (unless a local shadows it)
            elif q in self.consts:
                e.cval = self.fold_const(q)  # a constant (unless a local shadows it)
        elif k == 'field' and e.obj.kind == 'name' and e.obj.name in self.m.aliases and \
                self.qualify(f"{e.obj.name}.{e.name}", e) in self.consts:
            q = self.qualify(f"{e.obj.name}.{e.name}", e)     # mod.LIMIT
            return N('name', e.line, name=q, cval=self.fold_const(q))
        elif k == 'field' and e.obj.kind == 'name' and e.obj.name in self.m.aliases and \
                self.qualify(f"{e.obj.name}.{e.name}", e) in self.fns:
            q = self.qualify(f"{e.obj.name}.{e.name}", e)     # mod.f used as a value
            return N('name', e.line, name=q, fnq=q)
        elif k == 'new':
            e.struct = self.qualify(e.struct, e)
            if e.struct not in self.structs:
                self.err(e, f"unknown struct `{e.struct}`")
        elif k == 'method' and self.enum_ref(e.obj):          # Shape.Circle(2.0)
            return N('variant', e.line, enum=self.enum_ref(e.obj), name=e.name, args=list(e.args), kw=dict(e.kw or {}))
        elif k == 'field' and self.enum_ref(e.obj):           # Shape.Empty
            return N('variant', e.line, enum=self.enum_ref(e.obj), name=e.name, args=[], kw={})
        elif k == 'method' and e.obj.kind == 'name' and e.obj.name in self.m.aliases:
            # json.encode(x) / http.Response(...): a name from another module
            return self.call_or_new(e, f"{e.obj.name}.{e.name}", e.args, e.kw)
        elif k == 'method':
            q = self.qualify(e.name, e)
            if q in self.fns:
                e.name = q
        elif k == 'call':
            return self.call_or_new(e, e.fn, e.args, e.kw)
        return e

    def const_pattern(self, pat):
        """`MAX:` or `config.MAX:` as a match pattern names a constant: its value (unless an enum
        has a variant of that name)."""
        if pat[0] != 'variant' or pat[3]:
            return pat
        _, name, qual, _, line = pat
        if qual and qual in self.m.aliases:
            q = self.qualify(f"{qual}.{name}", None)
        elif qual or any(name in dict(n.variants) for n in self.structs.values() if n.kind == 'enum'):
            return pat
        else:
            q = self.qualify(name, None)
        if q not in self.consts:
            return pat
        lk, v = self.fold_const(q)
        return ('lit', N('lit', line, v=v, lk=lk), line)

    def enum_ref(self, obj):
        """`Shape` or `mod.Shape` used as a value: the qualified enum name, else None."""
        if obj.kind == 'name':
            name = obj.name
        elif obj.kind == 'field' and obj.obj.kind == 'name' and obj.obj.name in self.m.aliases:
            name = obj.obj.name + '.' + obj.name
        else:
            return None
        q = self.qualify(name, obj)
        node = self.structs.get(q)
        return q if node is not None and node.kind == 'enum' else None

    def call_or_new(self, e, name, args, kw):
        q = self.qualify(name, e)
        if q in self.structs:
            return N('new', e.line, struct=q, fields=dict(kw or {}), pos=list(args))
        if kw:
            self.err(e, "named arguments are only for building structs")
        if q in self.fns or q in BUILTINS:
            if q == 'http.serve' and len(args) > 1 and args[1].kind == 'name':
                h = self.qualify(args[1].name, args[1])
                if h in self.fns:
                    args[1].name = h
            return N('call', e.line, fn=q, args=list(args), local=name)
        if '.' in q:
            self.err(e, f"module `{q.split('.')[0]}` has no `{q.split('.', 1)[1]}`")
        return N('call', e.line, fn=q, args=list(args), local=name)

    # ---- constants: `const NAME = value`, computed here; uses of NAME become literals
    def fold_const(self, q):
        """(kind, value) of constant q, computing it (and the constants it uses) the first time."""
        if q in self.folded:
            if self.folded[q] is None:
                c = self.consts[q]
                raise CompileError(c.line, f"`const {c.name.split('.')[-1]}` depends on itself", c.file)
            return self.folded[q]
        c = self.consts[q]
        self.folded[q] = None
        r = Resolver(c.module, self.structs, self.fns, self.consts, self.folded)
        r.file, r.const = c.file, c
        val = r.fold(c.expr)
        if c.annot is not None:
            if c.annot not in ('int', 'float', 'str', 'bool'):
                r.cerr(f"a constant is an int, float, str, or bool, not {c.annot}")
            if c.annot != val[0]:
                r.cerr(f"`const {self.short(c)}` is declared as {c.annot} but the value is {val[0]}")
        self.folded[q] = val
        return val

    def short(self, c):
        return c.name.split('.')[-1]

    def cerr(self, msg):
        raise CompileError(self.const.line, msg, self.file)

    def cfail(self, detail):
        self.cerr(f"can't compute `const {self.short(self.const)}`: {detail}")

    def fold(self, e):
        k = e.kind
        if k == 'lit' and e.lk != 'ptr':
            return e.lk, e.v
        if k == 'name':
            q = self.qualify(e.name, e) if '.' not in e.name or e.name.split('.')[0] in self.m.aliases else e.name
            if q in self.consts:
                return self.fold_const(q)
            self.cerr(f"`{e.name}` isn't a constant (a `const` is computed from literals and other constants)")
        if k == 'field' and e.obj.kind == 'name' and e.obj.name in self.m.aliases:
            q = self.qualify(f"{e.obj.name}.{e.name}", e)
            if q in self.consts:
                return self.fold_const(q)
        if k in ('neg', 'not', 'bnot'):
            t, v = self.fold(e.e)
            op = {'neg': '-', 'not': 'not', 'bnot': '~'}[k]
            if k == 'neg' and t in ('int', 'float'):
                return t, wrap(-v) if t == 'int' else -v
            if k == 'not' and t == 'bool':
                return t, not v
            if k == 'bnot' and t == 'int':
                return t, ~v
            self.cfail(f"`{op}` doesn't work on {t}")
        if k == 'ifexpr':
            t, v = self.fold(e.cond)
            if t != 'bool':
                self.cfail("the condition must be a bool")
            a = self.fold(e.then if v else e.els)
            b = self.fold(e.els if v else e.then)
            if a[0] != b[0]:
                self.cfail(f"the two sides of `if ... else` have different types: {a[0]} and {b[0]}")
            return a
        if k == 'bin':
            return self.fold_bin(e)
        self.cerr(f"`const {self.short(self.const)}` must be computed from literals and other constants "
                  f"(no calls, variables, arrays, or maps)")

    def fold_bin(self, e):
        op = e.op
        ta, a = self.fold(e.l)
        if op in ('and', 'or'):
            if ta != 'bool':
                self.cfail(f"`{op}` needs bools, not {ta}")
            if (op == 'and') != a:              # false and ... / true or ...: the right side isn't evaluated
                return 'bool', a
            tb, b = self.fold(e.r)
            if tb != 'bool':
                self.cfail(f"`{op}` needs bools, not {tb}")
            return 'bool', b
        tb, b = self.fold(e.r)
        if op == 'in' and ta == tb == 'str':
            return 'bool', a in b
        if op == '*' and ta == 'str' and tb == 'int':
            return 'str', a * max(b, 0)
        if ta != tb or op == 'in':
            self.cfail(f"`{op}` doesn't work on {ta} and {tb}")
        t = ta
        if op in ('==', '!='):
            return 'bool', (a == b) == (op == '==')
        if op in ('<', '<=', '>', '>='):
            if t == 'bool':
                self.cfail(f"`{op}` doesn't work on bool and bool")
            if t == 'str':
                a, b = a.encode(), b.encode()
            return 'bool', {'<': a < b, '<=': a <= b, '>': a > b, '>=': a >= b}[op]
        if t == 'str' and op == '+':
            return 'str', a + b
        if t == 'float' and op in ('+', '-', '*', '/'):
            if op == '/' and b == 0:
                self.cfail("the result isn't a finite number")
            v = {'+': a + b, '-': a - b, '*': a * b, '/': a / b if b else 0}[op]
            if v != v or v in (float('inf'), float('-inf')):
                self.cfail("the result isn't a finite number")
            if v != 0 and abs(v) < 2.2250738585072014e-308:
                self.cfail("the result is too close to zero (a subnormal float)")
            return 'float', v
        if t != 'int':
            self.cfail(f"`{op}` doesn't work on {ta} and {tb}")
        if op in ('/', '%'):
            if b == 0:
                self.cfail("division by zero")
            q = abs(a) // abs(b) * (1 if (a < 0) == (b < 0) else -1)
            return 'int', wrap(q) if op == '/' else a - b * q
        if op in ('<<', '>>', '>>>'):
            if not 0 <= b <= 63:
                self.cfail(f"can't shift by {b}")
            if op == '<<':
                return 'int', wrap(a << b)
            if op == '>>':
                return 'int', a >> b
            return 'int', wrap((a % 2 ** 64) >> b)
        return 'int', wrap({'+': a + b, '-': a - b, '*': a * b, '&': a & b, '|': a | b, '^': a ^ b}[op])


def wrap(v):
    """A Python int as the 64-bit two's complement int Tern computes."""
    return (v + 2 ** 63) % 2 ** 64 - 2 ** 63
