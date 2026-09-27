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
        self.structs, self.fns = {}, {}


def find_module(name, project_dir, line, path):
    for base in (STD, project_dir):
        f = os.path.join(base, name + '.tn')
        if os.path.isfile(f):
            return [f]
        d = os.path.join(base, name)
        if os.path.isdir(d):
            files = sorted(os.path.join(d, x) for x in os.listdir(d) if x.endswith('.tn'))
            if files:
                return files
    raise CompileError(line, f"can't find module `{name}` (looked in std/ and {project_dir})", path)


def load_program(main_path):
    project_dir = os.path.dirname(os.path.abspath(main_path))
    modules, loading = {}, []

    def load(name, files):
        if name in modules:
            return modules[name]
        if name in loading:
            raise CompileError(1, f"import cycle: {' -> '.join(loading + [name])}", files[0])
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
                if n in m.structs or n in m.fns:
                    raise CompileError(node.line, f"`{n}` is defined twice in module `{name or 'main'}`", f)
                node.file, node.module = f, m
                ext = getattr(node, 'extern', None)
                if ext is not None and not getattr(ext, 'resolved', False):
                    # bundled C files and local headers are found next to the .tn file
                    here = os.path.dirname(os.path.abspath(f))
                    ext.sources = [os.path.join(here, s) for s in ext.sources]
                    ext.include_dir = here
                    ext.resolved = True
            m.structs.update(structs)
            m.fns.update(fns)
            imports += [(f,) + imp for imp in parser.imports]
        for f, line, mod, alias, names in imports:
            dep = load(mod, find_module(mod, project_dir, line, f))
            if alias:
                m.aliases[alias] = mod
            for n in names or []:
                if n.startswith('_'):
                    raise CompileError(line, f"`{n}` is private to module `{mod}`", f)
                if n not in dep.structs and n not in dep.fns and f"{mod}.{n}" not in BUILTINS:
                    raise CompileError(line, f"module `{mod}` has no `{n}`", f)
                m.from_names[n] = f"{mod}.{n}"
        loading.pop()
        modules[name] = m
        return m

    load('', [main_path])
    structs, fns = {}, {}
    for m in modules.values():
        for n, node in m.structs.items():
            node.name = m.prefix + n
            structs[node.name] = node
        for n, node in m.fns.items():
            node.name = m.prefix + n
            fns[node.name] = node
    for m in modules.values():
        Resolver(m, structs, fns).run()
    return structs, fns


class Resolver:
    """Rewrites names in one module to their qualified form."""

    def __init__(self, mod, structs, fns):
        self.m, self.structs, self.fns = mod, structs, fns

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
        if q in self.structs or q in self.fns:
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
