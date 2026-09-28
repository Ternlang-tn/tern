# Part of ternc, the Tern compiler. See compiler/__init__.py for the layout.
from .ast import N
from .types import *  # noqa: F401,F403 (type helpers and builtin tables)

# ============================================================== checker
#
# Types are strings: int float bool str void, "[T]" for arrays, struct names.
# The checker enforces:
#   1. parameters are read-only unless declared `mut` (internally "inout")
#   2. exclusivity: an `&x` argument never overlaps another argument of the same call
#   3. no use after a value is given to a `take` parameter (internally "sink")
#   4. race freedom: tasks in one `parallel:` block never touch a variable another task
#      writes; `parallel for` iterations may only write the element at their own index


def order_children(e):
    """An expression's subexpressions, in evaluation order (selfhost/checker.tn: order_children)."""
    return [x for x in _order_children(e) if x is not None]     # (None: a value missing after an error)


def _order_children(e):
    k = e.kind
    if k == 'fstr':
        return [x for part, x in e.parts if part == 'expr']
    if k in ('field', 'ref'):
        return [e.place] if k == 'ref' else [e.obj]
    if k == 'index':
        return [e.obj, e.idx]
    if k == 'slice':
        return [e.obj] + [x for x in (e.lo, e.hi) if x is not None]
    if k == 'method':
        return [e.obj] + list(e.args) + list((getattr(e, 'kw', None) or {}).values())
    if k == 'call':
        return list(e.args) + list((getattr(e, 'kw', None) or {}).values())
    if k == 'callv':
        return [e.callee] + list(e.args)
    if k == 'new':
        return list(getattr(e, 'pos', None) or []) + list((getattr(e, 'fields', None) or {}).values())
    if k == 'variant':
        return list(getattr(e, 'values', None) or [])
    if k == 'bin':
        return [e.l, e.r]
    if k in ('neg', 'not', 'bnot'):
        return [e.e]
    if k in ('array', 'tuple'):
        return list(e.items)
    if k == 'map':
        return [kv[0] for kv in e.items] + [kv[1] for kv in e.items]
    if k == 'fill':
        return [e.v, e.n]
    if k == 'ifexpr':
        return [e.cond, e.then, e.els]
    return []                                  # lit, name, lambda (its body is checked on its own)


BITOPS = ('&', '|', '^', '<<', '>>', '>>>')
SHIFTS = ('<<', '>>', '>>>')


def const_int(e):
    """The value of an int literal (or a negated one), else None."""
    if e.kind == 'lit' and e.lk == 'int':
        return e.v
    if e.kind == 'neg' and e.e.kind == 'lit' and e.e.lk == 'int':
        return -e.e.v
    return None


def empty_literal(e):
    return e.kind in ('array', 'map') and not e.items


def order_names(e, what):
    """what='reads': variables read in e (not the variable a `&place` names);
    what='refs': variables a `&place` in e names."""
    out = set()

    def walk(x):
        if x.kind == 'lambda':
            return
        if x.kind == 'ref':
            root = x.place
            while root.kind in ('field', 'index', 'slice'):
                if what == 'reads' and root.kind == 'index':
                    walk(root.idx)
                root = root.obj
            if what == 'refs' and root.kind == 'name':
                out.add(root.name)
            return
        if x.kind == 'name' and what == 'reads':
            out.add(x.name)
        for c in order_children(x):
            walk(c)
    walk(e)
    return out


class Checker:
    def __init__(self, structs, fns):
        self.structs, self.fns = structs, fns
        self.errors = []
        self.array_types = set()
        self.map_types = set()
        self.fn_types = set()
        self.handle_types = set()   # chan[T], task[T], shared[T]
        self.tuple_types = []       # (int,str), ... in the order first seen
        self.barriers = []      # closures being checked, outermost first (see check_closure)
        self.pushed = set()     # variables moved by `push` (Var ids are unique program-wide)

    def err(self, line, msg):
        e = (getattr(self, 'file', None) or '?', line, msg)
        if e not in self.errors:
            self.errors.append(e)

    def note_type(self, t, line):
        if t == '?' or t in PRIMS:
            return True
        if is_fn(t):
            modes, types, ret = fn_parts(t)
            if all(self.note_type(x, line) for x in types) and (ret == 'void' or self.note_type(ret, line)):
                self.fn_types.add(t)
                return True
            return False
        if is_arr(t):
            if self.note_type(elem(t), line):
                self.array_types.add(t)
                return True
            return False
        if is_map(t):
            k, v = map_kv(t)
            if k not in ('int', 'str'):
                self.err(line, f"map keys must be int or str, not {k}")
                return False
            if self.note_type(k, line) and self.note_type(v, line):
                self.map_types.add(t)
                return True
            return False
        if is_tuple(t):
            if all(self.note_type(x, line) for x in tuple_elems(t)):
                if t not in self.tuple_types:
                    self.tuple_types.append(t)
                return True
            return False
        if is_handle(t):
            kind, inner = handle_parts(t)
            if (inner == 'void' and kind == 'task') or self.note_type(inner, line):
                self.handle_types.add(t)
                return True
            return False
        if t in self.structs:
            return True
        self.err(line, f"unknown type `{t}`")
        return False

    def check(self):
        for st in self.structs.values():
            for _, ft in st.fields:
                self.note_type(ft, st.line)
            if getattr(st, 'cstruct', None) is not None:
                self.check_cstruct(st)
            for _, fs in (getattr(st, 'variants', None) or []):
                for _, ft in fs:
                    self.note_type(ft, st.line)
        self.check_struct_cycles()
        if 'main' not in self.fns and not getattr(self, 'lib', False):
            self.err(1, "no `fn main()` found (building a library? use `ternc build --lib`)")
        for f in self.fns.values():
            if f.name in BUILTINS:
                self.err(f.line, f"`{f.name}` is a builtin and can't be redefined")
            for p in f.params:
                self.note_type(p.pty, p.line)
            if f.ret != 'void':
                self.note_type(f.ret, f.line)
            if getattr(f, 'extern', None) is not None:
                self.check_extern(f)
            if getattr(f, 'export', False):
                self.check_export(f)
        for f in self.fns.values():
            if f.body is not None:
                self.check_fn(f)
        for t in self.tuple_types:          # tuples are anonymous structs with fields _0, _1, ...
            self.structs[t] = N('struct', 0, name=t, fields=[(f"_{i}", x) for i, x in enumerate(tuple_elems(t))],
                                tuple=True)
        return sorted(self.errors, key=lambda e: (e[0], e[1]))

    def is_cstruct(self, t):
        st = self.structs.get(t)
        return st is not None and getattr(st, 'cstruct', None) is not None

    def check_cstruct(self, st):
        """An extern struct holds only values C can store: numbers, bool, ptr, other C structs."""
        self.file = getattr(st, 'file', None)
        for fname, ft in st.fields:
            if ft not in C_SCALARS and not self.is_cstruct(ft):
                self.err(st.line, f"field `{fname}` of C struct `{st.name}` is {ft}; C struct fields can be "
                                  f"int, float, bool, ptr, or another extern struct")

    def check_extern(self, f):
        """Only values with a direct C form cross the boundary (see C_SCALARS / C_BUFFERS)."""
        self.file = getattr(f, 'file', None)
        for p in f.params:
            if p.mode == 'sink':
                self.err(p.line, f"`{f.name}` is a C function; `take` doesn't mean anything to C (drop it)")
            elif self.is_cstruct(p.pty):
                pass                                    # by value, or by pointer when `mut`
            elif c_param_type(p.pty, p.mode) is None:
                how = "a `mut` parameter can be int, float, bool, ptr, [int], or [float]" if p.mode == 'inout' else \
                    "use int, float, bool, str, ptr, [int], [float], or a function of int/float/bool/ptr values"
                self.err(p.line, f"`{p.pty}` can't cross the C boundary ({how})")
        if c_return_type(f.ret) is None and not self.is_cstruct(f.ret):
            self.err(f.line, f"`{f.name}` returns {f.ret}, which can't cross the C boundary "
                             f"(C functions return int, float, bool, str, ptr, or an extern struct)")
        if getattr(f, 'ret_owned', False) and f.ret != 'str':
            self.err(f.line, f"`take` on a result means Tern frees a C string with free(); `{f.name}` returns {f.ret}")

    def check_export(self, f):
        """Exported functions are called from C (or JS): plain values in, one value out."""
        self.file = getattr(f, 'file', None)
        if '.' in f.name:
            self.err(f.line, f"only the main program can export functions (`{f.name}`)")
        for p in f.params:
            if p.mode != 'let':
                self.err(p.line, f"exported `{f.name}` can't take `mut` or `take` parameters (C passes plain values)")
            elif p.pty not in C_SCALARS and p.pty != 'str':
                self.err(p.line, f"`{p.pty}` can't cross the C boundary (exported functions take int, float, bool, str, or ptr)")
        if c_return_type(f.ret) is None:
            self.err(f.line, f"exported `{f.name}` returns {f.ret}, which can't cross the C boundary "
                             f"(return int, float, bool, str, or ptr)")

    def fields_of(self, t):
        """(name, type) of everything stored by value in struct or enum t. A recursive enum
        field is boxed: stored as a one-element array, so the value stays finite."""
        if is_tuple(t):
            return [(f"_{i}", x) for i, x in enumerate(tuple_elems(t))]
        node = self.structs.get(t)
        if node is None:
            return []
        if node.kind != 'enum':
            return node.fields
        return [(f"{v}.{f}", '[' + ft + ']' if (v, f) in node.boxed else ft)
                for v, fs in node.variants for f, ft in fs]

    def box_recursive_enums(self):
        """enum Expr: Add(l: Expr, r: Expr) -- l and r would make Expr infinite, so they are
        boxed automatically (like Box in Rust, without writing it)."""
        def reaches(t, target, seen):
            if t == target:
                return True
            if t in seen or (t not in self.structs and not is_tuple(t)):
                return False
            return any(reaches(ft, target, seen | {t}) for _, ft in self.fields_of(t))
        changed = True
        while changed:
            changed = False
            for name, node in self.structs.items():
                if node.kind != 'enum':
                    continue
                for v, fs in node.variants:
                    for f, ft in fs:
                        if (v, f) not in node.boxed and reaches(ft, name, frozenset()):
                            node.boxed.add((v, f))
                            self.note_type('[' + ft + ']', node.line)
                            changed = True

    def check_struct_cycles(self):
        self.box_recursive_enums()
        state = {}

        def visit(name, line):
            if state.get(name) == 1:
                self.err(line, f"struct `{name}` contains itself by value (values can't be infinite; "
                               f"use an enum with a variant for \"none\", or an array)")
                return
            if state.get(name) == 2:
                return
            state[name] = 1
            for _, ft in self.fields_of(name):
                if ft in self.structs or is_tuple(ft):
                    visit(ft, self.structs[name].line if name in self.structs else line)
            state[name] = 2

        for name, st in self.structs.items():
            visit(name, st.line)

    # ---- scopes / variables
    def check_fn(self, f):
        self.file = getattr(f, 'file', None)
        self._check_fn(f)

    def _check_fn(self, f):
        """`xs = []` / `m = {}` take their type from the first push / m[k] = v, so a
        function whose empty collections got inferred is checked again, until no more
        get inferred (one inference can enable another: `for k in m: names.push(k)`)."""
        self.pending = []
        n_err = len(self.errors)
        self.check_fn_once(f)
        while any(getattr(st, 'inferred', None) for st in self.pending):
            del self.errors[n_err:]
            self.pending = []
            self.check_fn_once(f)
        for st in self.pending:
            if not getattr(st, 'inferred', None):
                self.err(st.line, f"can't tell what `{st.name}` holds; add a type, e.g. `{st.name}: [int] = []`")

    def check_fn_once(self, f):
        self.fn = f
        self.scopes = [{}]
        self.moved = set()
        self.logs = []          # one access log per enclosing task
        self.in_spawn = 0
        self.loop_depth = 0
        self.iterating = []     # variables being looped over by `for x in xs`
        self.matching = []      # variables being matched on
        for p in f.params:
            kind = 'param' if p.mode == 'let' else p.mode
            self.declare(p.name, p.pty, p.mode != 'let', kind, p.line)
        self.block(f.body, new_scope=False)
        if f.ret != 'void' and not always_returns(f.body):
            self.err(f.line, f"function `{f.name}` must end with a `return`")

    def declare(self, name, ty, mutable, kind, line):
        v = Var(name, ty, mutable, kind, line)
        self.scopes[-1][name] = v
        return v

    def find(self, name):
        for i in range(len(self.scopes) - 1, -1, -1):
            if name in self.scopes[i]:
                return self.captured(self.scopes[i][name], i)
        return None

    def captured(self, v, depth):
        """A variable from outside the closure(s) being checked is captured: each closure
        gets its own read-only copy, made when the closure is created."""
        view = v
        for b in self.barriers:
            if b.depth <= depth:
                continue
            if v.name not in b.proxies:
                proxy = Var(v.name, v.ty, False, 'capture', v.line)
                b.proxies[v.name] = proxy
                b.captures.append((v.name, view))
            view = b.proxies[v.name]
        return view

    def lookup(self, name, line):
        v = self.find(name)
        if v is not None:
            return v
        import os
        std = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'std', name + '.tn')
        if os.path.exists(std):
            self.err(line, f"`{name}` is a module; add `import {name}` at the top of this file")
        else:
            self.err(line, f"unknown variable `{name}`")
        return None

    def access(self, v, mode, line, idxvar=None):
        for lg in self.logs:
            lg.append((v, mode, line, idxvar))

    def read(self, v, line, idxvar=None):
        if v is None:
            return
        if v in self.moved and v in self.pushed:
            self.err(line, f"`{v.name}` was pushed into an array earlier and is gone (push `copy({v.name})` to keep it)")
        elif v in self.moved:
            self.err(line, f"`{v.name}` was handed to a `take` parameter earlier and is gone (pass `copy({v.name})` to keep it)")
        self.access(v, 'r', line, idxvar)

    def idx_var(self, idx):
        if idx is not None and idx.kind == 'name':
            for sc in reversed(self.scopes):
                if idx.name in sc:
                    return sc[idx.name]
        return None

    def block(self, stmts, new_scope=True):
        if new_scope:
            self.scopes.append({})
        for st in stmts:
            self.stmt(st)
            self.order_stmt(st)
        if new_scope:
            self.scopes.pop()

    # ---- evaluation order: calls in an expression run before the plain reads around them
    # (they're computed first, into temporaries). So reading `x` and then changing it with a
    # call's `&x` further along the same expression would read the new value; that's refused.
    ORDER_EXPRS = {'decl': ('expr',), 'assign': ('expr',), 'unpack': ('expr',), 'exprstmt': ('expr',), 'return': ('expr',),
                   'if': ('cond',), 'while': ('cond',), 'for': ('lo', 'hi'), 'foreach': ('iter',),
                   'match': ('subject',)}

    def order_stmt(self, st):
        for a in self.ORDER_EXPRS.get(st.kind, ()):
            if getattr(st, a, None) is not None:
                self.order_expr(getattr(st, a))

    def order_expr(self, e):
        k = e.kind
        if k == 'lambda':
            return
        ops = []
        if k in ('call', 'method', 'callv'):
            ops = list(e.args)
        elif k == 'bin' and e.op not in ('and', 'or'):
            ops = [e.l, e.r]
        elif k in ('array', 'tuple'):
            ops = list(e.items)
        elif k == 'fstr':
            ops = [x for part, x in e.parts if part == 'expr']
        for i in range(len(ops)):
            reads = order_names(ops[i], 'reads')
            for j in range(i + 1, len(ops)):
                later = set() if ops[j].kind == 'ref' else order_names(ops[j], 'refs')   # a direct `&x`: exclusivity's job
                for name in sorted(reads & later):
                    self.err(ops[i].line, f"can't read `{name}` here: a call later in this expression changes it "
                                          f"with `&{name}`, and that call runs first. Read `{name}` into a variable "
                                          f"on the line before")
        for x in order_children(e):
            self.order_expr(x)

    # ---- statements
    def stmt(self, st):
        k = st.kind
        if k == 'decl' and getattr(st, 'const_clash', False):
            self.err(st.line, f"`{st.name}` is a constant; a variable needs another name")
        if k == 'decl':
            empty = st.annot is None and st.expr.kind in ('array', 'map') and not st.expr.items
            if empty and getattr(st, 'inferred', None):
                st.annot = st.inferred
            elif empty:
                ty = '[?]' if st.expr.kind == 'array' else '{?:?}'
                st.ty = ty
                st.var = self.declare(st.name, ty, True, 'var', st.line)
                st.var.pending = st
                self.pending.append(st)
                return
            if st.annot:
                self.note_type(st.annot, st.line)
            t = self.expr(st.expr, st.annot)
            if st.annot and not compat(t, st.annot):
                self.err(st.line, f"`{st.name}` is declared as {st.annot} but the value is {t}")
            ty = st.annot or t
            if ty == 'void':
                self.err(st.line, "this expression has no value")
            st.ty = ty
            st.var = self.declare(st.name, ty, True, 'var', st.line)
        elif k == 'assign' and st.target.kind == 'name' and self.find(st.target.name) is None and \
                getattr(st.target, 'cval', None) is not None:
            self.err(st.line, f"can't assign to `{st.target.name}`: it is a constant")
            self.expr(st.expr)
        elif k == 'assign' and st.target.kind == 'name' and self.find(st.target.name) is None:
            # `x = value` introduces x
            st.kind, st.name, st.mutable, st.annot = 'decl', st.target.name, True, None
            self.stmt(st)
        elif k == 'assign':
            tt = self.place_type(st.target)
            t = self.expr(st.expr, tt)
            if not compat(t, tt):
                self.err(st.line, f"can't assign {t} to `{show(st.target)}` of type {tt}")
            if st.target.kind == 'index' and st.target.obj.kind == 'name':
                v = self.find(st.target.obj.name)
                if v is not None and v.ty == '{?:?}' and st.target.idx.ty not in (None, '?') and t != '?':
                    v.pending.inferred = '{' + st.target.idx.ty + ':' + t + '}'
            if st.target.kind == 'name':
                v = self.find(st.target.name)
                if v is not None and v.ty == '?':
                    v.ty = t                      # first assignment inside `parallel:` fixes the type
                    self.note_type(t, st.line)
            self.write_place(st.target, st.line, is_assign=True)
        elif k == 'unpack':
            self.unpack(st)
        elif k == 'if':
            self.cond(st.cond)
            before = set(self.moved)
            self.block(st.then)
            after_then = self.moved
            self.moved = before
            self.block(st.els)
            self.moved |= after_then
        elif k == 'while':
            self.cond(st.cond)
            self.loop_body(st.body, st.line)
        elif k == 'for':
            for e in (st.lo, st.hi):
                if not compat(self.expr(e), 'int'):
                    self.err(st.line, "range bounds must be int")
            self.scopes.append({})
            st.v = self.declare(st.var, 'int', False, 'loop', st.line)
            self.loop_body(st.body, st.line)
            self.scopes.pop()
        elif k == 'foreach':
            t = self.expr(st.iter)
            if t not in ('?', 'str') and not is_arr(t) and not is_map(t) and not t.startswith('chan['):
                self.err(st.line, f"can only loop over an array, a str, a map, or a channel, not {t} (for a range, write `for i in 0..n:`)")
            path = place_path(st.iter)
            root = self.find(path[0]) if path else None
            self.scopes.append({})
            if t.startswith('chan['):
                first, second = handle_parts(t)[1], None     # for x in ch: until it's closed
                if st.var2:
                    self.err(st.line, "a channel gives one value at a time: `for x in ch:`")
            elif is_map(t):
                first, second = map_kv(t)            # for k in m / for k, v in m
            elif is_arr(t) or t == 'str':
                item = elem(t) if is_arr(t) else 'str'
                first, second = ('int', item) if st.var2 else (item, None)   # for x in xs / for i, x in xs
            else:
                first, second = '?', '?'
            st.v = self.declare(st.var, first, False, 'loop', st.line)
            if st.var2:
                st.v2 = self.declare(st.var2, second or '?', False, 'loop', st.line)
            self.iterating.append(root)
            self.loop_body(st.body, st.line)
            self.iterating.pop()
            self.scopes.pop()
        elif k == 'match':
            self.check_match(st)
        elif k in ('break', 'continue'):
            if self.loop_depth == 0:
                self.err(st.line, f"`{k}` is only allowed inside a loop")
        elif k == 'pass':
            pass
        elif k == 'do':
            self.err(st.line, "`do:` groups several statements into one task, so it only works directly inside `parallel:`")
        elif k == 'return':
            if self.in_spawn:
                self.err(st.line, "`return` isn't allowed inside `parallel`; assign the result to a variable and return after the block")
            ret = self.fn.ret
            if st.expr is None:
                if ret != 'void':
                    self.err(st.line, f"`{self.fn.name}` must return a {ret}")
            else:
                t = self.expr(st.expr, ret)
                if ret == 'void':
                    self.err(st.line, f"`{self.fn.name}` doesn't return a value")
                elif not compat(t, ret):
                    self.err(st.line, f"`{self.fn.name}` returns {ret}, not {t}")
        elif k == 'exprstmt':
            self.expr(st.expr)
        elif k == 'fndecl':
            f = st.fn
            for p in f.params:
                self.note_type(p.pty, p.line)
            t = fn_type([p.mode for p in f.params], [p.pty for p in f.params], f.ret)
            self.note_type(t, st.line)
            self.check_closure(st, [(p.name, p.mode, p.pty, p.line) for p in f.params], f.ret,
                               body=f.body, name=f.name, self_type=t)
            st.ty = t
            st.var = self.declare(f.name, t, False, 'fnlocal', st.line)
        elif k == 'scope':
            self.scope(st)

    def unpack(self, st):
        """`a, b = value`: value is a tuple of as many values; each target is a new variable,
        an existing variable, field, or element, or `_` (skipped)."""
        want = None
        if all(t.kind in ('name', 'field', 'index') for t in st.targets):
            tys = [self.peek_type(t) if not (t.kind == 'name' and (t.name == '_' or self.find(t.name) is None))
                   else None for t in st.targets]
            if all(tys):
                want = '(' + ','.join(tys) + ')'
        t = self.expr(st.expr, want)
        n = len(st.targets)
        if t != '?' and not is_tuple(t):
            self.err(st.line, f"`{', '.join(show(x) for x in st.targets)} = ...` needs a tuple of {n} values, not {t}")
            t = '?'
        elems = tuple_elems(t) if t != '?' else ['?'] * n
        if len(elems) != n:
            self.err(st.line, f"the value is a tuple of {len(elems)} values, but there are {n} names on the left")
            elems = (elems + ['?'] * n)[:n]
        st.new = []
        for x, et in zip(st.targets, elems):
            if x.kind == 'name' and x.name == '_':
                st.new.append(False)
                continue
            if x.kind == 'name' and self.find(x.name) is None:
                if getattr(x, 'cval', None) is not None:
                    self.err(st.line, f"can't assign to `{x.name}`: it is a constant")
                if et == 'void':
                    self.err(st.line, "this expression has no value")
                x.ty = et
                self.note_type(et, st.line)
                st.new.append(True)
                self.declare(x.name, et, True, 'var', st.line)
                continue
            st.new.append(False)
            tt = self.place_type(x)
            x.ty = tt
            if not compat(et, tt):
                self.err(st.line, f"can't assign {et} to `{show(x)}` of type {tt}")
            self.write_place(x, st.line, is_assign=True)

    def check_variant(self, e):
        node = self.structs[e.enum]
        fields = dict(node.variants).get(e.name)
        if fields is None:
            self.err(e.line, f"{e.enum} has no variant `{e.name}` (it has {', '.join(v for v, _ in node.variants)})")
            for a in e.args + list(e.kw.values()):
                self.expr(a)
            return e.enum
        names = [f for f, _ in fields]
        given = dict(zip(names, e.args))
        if len(e.args) > len(names):
            self.err(e.line, f"{e.enum}.{e.name} takes {len(names)} value(s), got {len(e.args) + len(e.kw)}")
        for f, x in e.kw.items():
            if f not in names:
                self.err(e.line, f"{e.enum}.{e.name} has no field `{f}`")
            elif f in given:
                self.err(e.line, f"field `{f}` given twice")
            given[f] = x
        for f, ft in fields:
            if f not in given:
                self.err(e.line, f"missing `{f}` in {e.enum}.{e.name}")
                continue
            t = self.expr(given[f], ft)
            if not compat(t, ft):
                self.err(given[f].line, f"`{f}` is {ft}, not {t}")
        e.values = [given.get(f) for f, _ in fields]     # in declaration order
        return e.enum

    def check_match(self, st):
        t = self.expr(st.subject)
        node = self.structs.get(t)
        enum = node if node is not None and node.kind == 'enum' else None
        if enum is None and t not in ('int', 'str', 'bool', '?'):
            self.err(st.line, f"match works on enums, int, str, and bool, not {t}")
        path = place_path(st.subject)
        root = self.find(path[0]) if path else None
        before, moved_after = set(self.moved), set()
        seen, has_any = [], False
        for pat, body in st.arms:
            self.moved = set(before)
            self.scopes.append({})
            if pat[0] == 'any':
                has_any = True
            elif pat[0] == 'lit':
                lt = self.expr(pat[1])
                if enum is not None:
                    self.err(pat[2], f"{t} is an enum: match its variants, not {lt} values")
                elif not compat(lt, t):
                    self.err(pat[2], f"this pattern is {lt}, but the value being matched is {t}")
            else:
                _, vname, qual, binds, line = pat
                if enum is None:
                    if t != '?':
                        self.err(line, f"`{vname}` is a variant pattern, but the value being matched is {t}")
                    self.scopes.pop()
                    continue
                fields = dict(enum.variants).get(vname)
                if fields is None:
                    self.err(line, f"{t} has no variant `{vname}` (it has {', '.join(v for v, _ in enum.variants)})")
                    self.scopes.pop()
                    continue
                if qual and not t.endswith(qual.split('.')[-1]):
                    self.err(line, f"`{qual}.{vname}` doesn't match a {t}")
                if vname in seen:
                    self.err(line, f"`{vname}` is already handled above")
                seen.append(vname)
                if binds and len(binds) != len(fields):
                    self.err(line, f"{t}.{vname} has {len(fields)} value(s): write `{vname}({', '.join(f for f, _ in fields)})`")
                for b, (f, ft) in zip(binds, fields):
                    if b != '_':
                        self.declare(b, ft, False, 'loop', line)
            self.matching.append(root)                # the matched value can't change inside an arm
            self.block(body)
            self.matching.pop()
            self.scopes.pop()
            moved_after |= self.moved
        self.moved = moved_after
        missing = [v for v, _ in enum.variants if v not in seen] if enum is not None else []
        st.exhaustive = has_any or (enum is not None and not missing)
        if enum is not None and missing and not has_any:
            self.err(st.line, f"match on {t} doesn't handle {', '.join(missing)} (add them, or a `_:` arm)")

    def cond(self, e):
        if not compat(self.expr(e), 'bool'):
            self.err(e.line, "condition must be a bool")

    def loop_body(self, body, line):
        before = set(self.moved)
        start = Var.counter
        self.loop_depth += 1
        self.block(body)
        self.loop_depth -= 1
        for v in self.moved - before:
            if v.id <= start:
                self.err(line, f"`{v.name}` is handed over inside this loop, so the next pass would use it after it's gone (pass `copy({v.name})`)")

    def scope(self, st):
        summaries = []
        # `x = f()` as a whole task, with x new: x lives on after the block
        st.hoisted = []
        for t in st.tasks:
            if (t.kind == 'spawn' and len(t.body) == 1 and t.body[0].kind == 'assign'
                    and t.body[0].target.kind == 'name' and self.find(t.body[0].target.name) is None):
                st.hoisted.append(self.declare(t.body[0].target.name, '?', True, 'var', t.line))
        before = set(self.moved)
        moved_after = set()
        saved_loop, saved_iter = self.loop_depth, self.iterating
        self.loop_depth, self.iterating = 0, []
        for t in st.tasks:
            self.moved = set(before)
            if t.kind == 'spawnfor':
                # bounds are evaluated before any task starts, so they aren't task accesses
                for e in (t.lo, t.hi):
                    if not compat(self.expr(e), 'int'):
                        self.err(t.line, "range bounds must be int")
            start = Var.counter
            log = []
            self.logs.append(log)
            self.in_spawn += 1
            self.scopes.append({})
            iv = None
            if t.kind == 'spawnfor':
                iv = self.declare(t.var, 'int', False, 'let', t.line)
                t.v = iv
            self.block(t.body, new_scope=False)
            self.scopes.pop()
            self.in_spawn -= 1
            self.logs.pop()
            moved_after |= self.moved
            outer = [(v, m, l, ix) for v, m, l, ix in log if v.id <= start]
            per_var = {}
            for v, m, l, ix in outer:
                per_var.setdefault(v, []).append((m, l, ix))
            t.unique_names = []
            if iv is not None:
                for v, accs in per_var.items():
                    own_elem = [a for a in accs if a[2] is iv]
                    other = [a for a in accs if a[2] is not iv]
                    bad_writes = [a for a in other if a[0] == 'w']
                    if bad_writes:
                        self.err(bad_writes[0][1],
                                 f"iterations of `parallel for` run at the same time, so writing `{v.name}` from every iteration would race; " +
                                 (f"write only `{v.name}[{t.var}]`" if is_arr(v.ty) else "store per-iteration results in an array indexed by `" + t.var + "`") + ", or combine results after the loop")
                    elif any(a[0] == 'w' for a in own_elem) and other:
                        self.err(other[0][1],
                                 f"each iteration writes `{v.name}[{t.var}]`, so reading any other part of `{v.name}` inside the loop would race")
                    elif any(a[0] == 'w' for a in own_elem):
                        if not is_arr(v.ty):
                            self.err(t.line, f"`{v.name}` is not an array")
                        t.unique_names.append(v.name)
            summaries.append((t, {v: {m: l for m, l, _ in reversed(accs)} for v, accs in per_var.items()}))
        self.loop_depth, self.iterating = saved_loop, saved_iter
        for v in st.hoisted:
            if v.ty == '?':
                self.err(st.line, f"can't tell the type of `{v.name}`")
                v.ty = 'int'
        self.moved = moved_after
        for a in range(len(summaries)):
            for b in range(a + 1, len(summaries)):
                ta, da = summaries[a]
                tb, db = summaries[b]
                for v in sorted(da.keys() & db.keys(), key=lambda v: v.id):
                    wa, wb = 'w' in da[v], 'w' in db[v]
                    if wa or wb:
                        self.err(tb.line,
                                 f"data race on `{v.name}`: the task on line {ta.line} {'writes' if wa else 'reads'} it "
                                 f"while the task on line {tb.line} {'writes' if wb else 'reads'} it at the same time. "
                                 f"Give each task its own variable and combine them after the block")

    # ---- places
    def place_type(self, e):
        if e.kind == 'name':
            v = self.lookup(e.name, e.line)
            return v.ty if v else '?'
        if e.kind == 'field':
            t = self.place_type(e.obj)
            if is_tuple(t):
                e.name = tuple_field(e.name)
            return self.field_type(t, e.name, e.line)
        if e.kind == 'index':
            t = self.place_type(e.obj)
            if t == 'str':
                self.err(e.line, "strings can't be changed in place; build a new one, e.g. `s = s[..i] + x + s[i + 1..]`")
            self.check_key(t, e)
            return self.elem_type(t, e.line)
        return '?'

    def write_place(self, e, line, is_assign):
        path = place_path(e)
        if path is None:
            self.err(line, "can only modify a variable, field, or element")
            return
        v = self.lookup(path[0], line)
        if v is None:
            return
        if not v.mutable:
            if v.kind == 'capture':
                self.err(line, f"can't modify `{v.name}` here: this function has its own copy of it, made when the "
                               f"function was created (return a new value, or take it as a `mut` parameter)")
            elif v.kind in ('fnlocal', 'fnself'):
                self.err(line, f"can't assign to function `{v.name}`")
            elif v.kind == 'param':
                self.err(line, f"can't modify parameter `{v.name}`: parameters are read-only unless declared `mut`")
            else:
                self.err(line, f"can't modify loop variable `{v.name}`")
        if v in self.matching:
            self.err(line, f"can't change `{v.name}` inside a `match` on it (its values are in use); "
                           f"change it after the match")
        elif v in self.iterating and is_map(v.ty):
            self.err(line, f"can't modify `{v.name}` while looping over it; loop over a copy of its keys instead: `for k in {v.name}.keys():`")
        elif v in self.iterating:
            self.err(line, f"can't modify `{v.name}` while looping over it; loop over indices instead: `for i in 0..len({v.name}):`")
        if is_assign and not path[1]:
            self.moved.discard(v)
        elif v in self.moved and v in self.pushed:
            self.err(line, f"`{v.name}` was pushed into an array earlier and is gone")
        elif v in self.moved:
            self.err(line, f"`{v.name}` was handed to a `take` parameter earlier and is gone")
        self.access(v, 'w', line, self.idx_var(root_index(e)))

    def check_key(self, t, e):
        if is_map(t):
            k = map_kv(t)[0]
            if not compat(self.expr(e.idx, k), k):
                self.err(e.line, f"this map's keys are {k}")
        elif not compat(self.expr(e.idx), 'int'):
            self.err(e.line, "array index must be an int")

    def field_type(self, t, name, line):
        if t == '?':
            return '?'
        if is_tuple(t):
            ft = dict(self.fields_of(t)).get(name)
            if ft is None:
                self.err(line, f"{t} has no field `{name}` (its values are .0 to .{len(tuple_elems(t)) - 1})")
                return '?'
            return ft
        if t in self.structs:
            if self.structs[t].kind == 'enum':
                self.err(line, f"{t} is an enum: use `match` to get at its values")
                return '?'
            for fname, ft in self.structs[t].fields:
                if fname == name:
                    return ft
        self.err(line, f"{t} has no field `{name}`")
        return '?'

    def elem_type(self, t, line):
        if t == '?':
            return '?'
        if t == 'str':
            return 'str'          # s[i] is a one-byte string
        if is_arr(t):
            return elem(t)
        if is_map(t):
            return map_kv(t)[1]
        self.err(line, f"can't index into {t}")
        return '?'

    # ---- expressions
    def expr(self, e, expected=None):
        e.ty = self._expr(e, expected)
        return e.ty

    def _expr(self, e, expected):
        k = e.kind
        if k == 'lit':
            return e.lk
        if k == 'name':
            v = self.find(e.name)
            if v is None and getattr(e, 'cval', None) is not None:    # a constant: its value
                e.kind, (e.lk, e.v) = 'lit', e.cval
                return e.lk
            if v is None and getattr(e, 'fnq', None):          # a function used as a value
                f = self.fns[e.fnq]
                e.fnval = e.fnq
                t = fn_type([p.mode for p in f.params], [p.pty for p in f.params], f.ret)
                if getattr(f, 'extern', None) is not None:
                    self.err(e.line, f"`{e.name}` is a C function; wrap it in a Tern function to use it as a value")
                self.note_type(t, e.line)
                return t
            v = v or self.lookup(e.name, e.line)
            self.read(v, e.line)
            return v.ty if v else '?'
        if k == 'field':
            t = self.expr(e.obj)
            if is_tuple(t):
                e.name = tuple_field(e.name)
            return self.field_type(t, e.name, e.line)
        if k == 'tuple':
            want = tuple_elems(expected) if expected and is_tuple(expected) else []
            if len(e.items) < 2:
                self.err(e.line, "a tuple has two or more values: `(a, b)`")
            ts = []
            for i, x in enumerate(e.items):
                xt = self.expr(x, want[i] if len(want) == len(e.items) else None)
                if xt == 'void':
                    self.err(x.line, "this expression has no value")
                ts.append(xt)
            if '?' in ts:
                return '?'
            t = '(' + ','.join(ts) + ')'
            self.note_type(t, e.line)
            return t
        if k == 'index':
            if e.obj.kind == 'name':
                v = self.lookup(e.obj.name, e.line)
                self.read(v, e.line, self.idx_var(e.idx))
                e.obj.ty = t = v.ty if v else '?'
            else:
                t = self.expr(e.obj)
            self.check_key(t, e)
            return self.elem_type(t, e.line)
        if k == 'bin':
            return self.binop(e)
        if k == 'neg':
            t = self.expr(e.e)
            if t not in ('int', 'float', '?'):
                self.err(e.line, f"can't negate {t}")
            return t
        if k == 'not':
            if not compat(self.expr(e.e), 'bool'):
                self.err(e.line, "`not` needs a bool")
            return 'bool'
        if k == 'bnot':
            t = self.expr(e.e)
            if not compat(t, 'int'):
                self.err(e.line, f"`~` works on an int, not {t}")
            return 'int'
        if k == 'array':
            want = elem(expected) if expected and is_arr(expected) else None
            if not e.items:
                if want is None:
                    self.err(e.line, "can't tell the type of an empty array; add a type, e.g. `xs: [int] = []`")
                    return '?'
                t = want
            else:
                t = None
                for it in e.items:
                    it_t = self.expr(it, want or t)
                    if t is None:
                        t = it_t
                    elif not compat(t, it_t):
                        self.err(it.line, f"array mixes {t} and {it_t}")
            at = '[' + t + ']'
            self.note_type(at, e.line)
            return at
        if k == 'fstr':
            for kind, part in e.parts:
                if kind == 'expr':
                    t = self.expr(part)
                    if t not in ('int', 'float', 'bool', 'str', '?'):
                        self.err(e.line, f"f-strings can show int, float, bool, or str values, not {t}")
            return 'str'
        if k == 'slice':
            t = self.expr(e.obj)
            for b in (e.lo, e.hi):
                if b is not None and not compat(self.expr(b), 'int'):
                    self.err(e.line, "slice bounds must be ints")
            if t != '?' and t != 'str' and not is_arr(t):
                self.err(e.line, f"can only slice a str or an array, not {t}")
            return t
        if k == 'map':
            kt, vt = map_kv(expected) if expected and is_map(expected) else (None, None)
            if not e.items:
                if kt is None:
                    self.err(e.line, "can't tell the type of an empty map; add a type, e.g. `m: {str: int} = {}`")
                    return '?'
            for key, val in e.items:
                a = self.expr(key, kt)
                b = self.expr(val, vt)
                if kt is None:
                    kt, vt = a, b
                elif not compat(a, kt) or not compat(b, vt):
                    self.err(key.line, f"map mixes {kt}: {vt} with {a}: {b}")
            mt = '{' + kt + ':' + vt + '}'
            self.note_type(mt, e.line)
            return mt
        if k == 'ifexpr':
            return self.if_expr(e, expected)
        if k == 'fill':
            want = elem(expected) if expected and is_arr(expected) else None
            t = self.expr(e.v, want)
            if not compat(self.expr(e.n), 'int'):
                self.err(e.line, "`[value] * n`: n must be an int")
            at = '[' + t + ']'
            self.note_type(at, e.line)
            return at
        if k == 'method':
            # x.f(a, b) means f(x, a, b), or f(&x, a, b) when f's first parameter is `mut`.
            # f is looked up normally, then in the module that defines x's type (d.exec -> db.exec).
            alias = METHOD_ALIASES.get((self.recv_type(e.obj), e.name.rsplit('.', 1)[-1]))    # (web) see types.py
            if alias == 'json.decode' and len(e.args) == 1:        # req.json(&v): json.decode(req.body, &v)
                e.kind, e.fn, e.args = 'call', alias, [N('field', e.line, obj=e.obj, name='body')] + e.args
                return self.call(e, expected)
            if alias and alias != 'json.decode':
                e.name = alias
            f0 = self.fns.get(e.name)
            if f0 is not None and f0.params and '.' in e.name:
                # a function of this module shares the name but takes something else: the
                # receiver's own method wins (ch.next(&x) in a module that defines `next`)
                rt = self.recv_type(e.obj) or '?'
                if rt != '?' and not compat(f0.params[0].pty, rt):
                    base = e.name.rsplit('.', 1)[-1]
                    if is_handle(rt) and 'task.' + base in TASK_FNS:
                        e.name = 'task.' + base
                    elif rt in self.structs and '.' in rt and (rt.rsplit('.', 1)[0] + '.' + base in self.fns or
                                                               rt.rsplit('.', 1)[0] + '.' + base in BUILTINS):
                        e.name = rt.rsplit('.', 1)[0] + '.' + base
            if e.name not in self.fns and 'task.' + e.name in TASK_FNS and is_handle(self.recv_type(e.obj) or ''):
                e.name = 'task.' + e.name              # ch.send(v), h.join(), s.update(f)
            if e.name not in self.fns and e.name not in BUILTINS:
                ot = self.expr(e.obj)
                if ot in self.structs and is_fn(dict(self.fields_of(ot)).get(e.name, '')):
                    # s.on_click(x): calling a function stored in a field
                    e.kind, e.callee = 'callv', N('field', e.line, obj=e.obj, name=e.name)
                    return self.call_value(e, expected)
                if ot in self.structs and '.' in ot:
                    cand = ot.rsplit('.', 1)[0] + '.' + e.name
                    if (cand in self.fns or cand in BUILTINS) and not e.name.startswith('_'):
                        e.name = cand
            f = self.fns.get(e.name)
            modes = [p.mode for p in f.params] if f else BUILTINS.get(e.name) or ['let']
            if modes and modes[0] == 'inout':
                if place_path(e.obj) is None:
                    self.err(e.line, f"`{e.name}` modifies its receiver, so it needs a variable, field, or element")
                recv = N('ref', e.line, place=e.obj)
            else:
                recv = e.obj
            e.kind, e.fn, e.args = 'call', e.name, [recv] + e.args
            return self.call(e, expected)
        if k == 'lambda':
            return self.check_lambda(e, expected)
        if k == 'callv':
            return self.call_value(e, expected)
        if k == 'variant':
            return self.check_variant(e)
        if k == 'new' and self.structs.get(e.struct) is not None and self.structs[e.struct].kind == 'enum':
            self.err(e.line, f"{e.struct} is an enum: build one of its variants, e.g. `{e.struct}.{self.structs[e.struct].variants[0][0]}(...)`")
            return e.struct
        if k == 'new':
            st = self.structs[e.struct]
            names = [f for f, _ in st.fields]
            if e.pos:
                if len(e.pos) + len(e.fields) > len(names):
                    self.err(e.line, f"{e.struct} has {len(names)} fields, got {len(e.pos) + len(e.fields)} values")
                for f, x in zip(names, e.pos):
                    if f in e.fields:
                        self.err(e.line, f"field `{f}` given twice")
                    e.fields[f] = x
                e.fields = {f: e.fields[f] for f in names if f in e.fields} | \
                           {f: x for f, x in e.fields.items() if f not in names}
                e.pos = []
            for f in names:
                if f not in e.fields:
                    self.err(e.line, f"missing field `{f}` in {e.struct}")
            for f, x in e.fields.items():
                if f not in names:
                    self.err(e.line, f"{e.struct} has no field `{f}`")
                    self.expr(x)
                else:
                    ft = dict(st.fields)[f]
                    xt = self.expr(x, ft)
                    if not compat(xt, ft):
                        self.err(x.line, f"field `{f}` is {ft}, not {xt}")
            return e.struct
        if k == 'ref':
            self.err(e.line, "`&` is only for passing an argument to a `mut` parameter")
            return '?'
        if k == 'call':
            return self.call(e, expected)
        return '?'

    def if_expr(self, e, expected):
        """`a if cond else b`: only one side runs, so each may hand over values on its own.
        An empty `[]` / `{}` on the left takes its type from the right."""
        self.cond(e.cond)
        before = set(self.moved)
        first, second = (e.els, e.then) if expected is None and empty_literal(e.then) else (e.then, e.els)
        a = self.expr(first, expected)
        moved_first, self.moved = self.moved, before
        b = self.expr(second, expected or (a if a not in ('?', 'void') else None))
        self.moved |= moved_first
        if first is e.els:
            a, b = b, a
        if a == 'void' or b == 'void':
            self.err(e.line, "this expression has no value")
        if not compat(a, b):
            self.err(e.line, f"the two sides of `if ... else` have different types: {a} and {b}")
        return a if a != '?' else b

    def peek_type(self, e):
        """The type of a variable, field, or element, looked up without counting as a read
        (so choosing which function `x.f()` means doesn't report x twice). None otherwise."""
        if e.kind == 'name':
            v = self.find(e.name)
            return v.ty if v is not None else None
        if e.kind in ('field', 'index'):
            t = self.peek_type(e.obj)
            if t is None or t == '?':
                return None
            if e.kind == 'index':
                return elem(t) if is_arr(t) else map_kv(t)[1] if is_map(t) else None
            if is_tuple(t):
                return dict(self.fields_of(t)).get(tuple_field(e.name))
            node = self.structs.get(t)
            if node is None or node.kind == 'enum':
                return None
            return dict(node.fields).get(e.name)
        return None

    def recv_type(self, e):
        """The receiver's type for choosing a method: peeked for variables and fields (no
        read recorded), checked for anything else (a call, a literal)."""
        if e.kind in ('name', 'field', 'index'):
            return self.peek_type(e)
        return self.expr(e)

    def binop(self, e):
        op = e.op
        if op in ('and', 'or'):
            for x in (e.l, e.r):
                if not compat(self.expr(x), 'bool'):
                    self.err(e.line, f"`{op}` needs bools")
            return 'bool'
        if op == 'in':
            a = self.expr(e.l)
            b = self.expr(e.r)
            if b == 'str':
                if not compat(a, 'str'):
                    self.err(e.line, f"`in` a str looks for a substring, not {a}")
            elif is_arr(b):
                if not compat(a, elem(b)) or elem(b) not in ('int', 'float', 'bool', 'str'):
                    self.err(e.line, f"`in` needs an element of {b}")
            elif is_map(b):
                if not compat(a, map_kv(b)[0]):
                    self.err(e.line, f"`in` needs a key of {b}")
            elif b != '?':
                self.err(e.line, f"`in` works on str, arrays, and maps, not {b}")
            return 'bool'
        a = self.expr(e.l)
        b = self.expr(e.r, a if a != '?' else None)
        if op in BITOPS:
            return self.bitop(e, a, b)
        if op == '*' and a == 'str' and b in ('int', '?'):
            return 'str'                         # "ab" * 3 == "ababab"
        if not compat(a, b):
            self.err(e.line, f"`{op}` with mismatched types {a} and {b} (use float()/int() to convert)")
        t = a if a != '?' else b
        if op in ('==', '!=') and t in self.structs and self.structs[t].kind == 'enum':
            if any(fs for _, fs in self.structs[t].variants):
                self.err(e.line, f"`{op}` compares enums whose variants carry no values; use `match` for {t}")
            return 'bool'
        if op in ('==', '!='):
            if t not in ('int', 'float', 'bool', 'str', 'ptr', '?'):
                self.err(e.line, f"`{op}` only compares int, float, bool, or str (not {t})")
            return 'bool'
        if op in ('<', '<=', '>', '>='):
            if t not in ('int', 'float', 'str', '?'):
                self.err(e.line, f"`{op}` needs numbers or strings, not {t}")
            return 'bool'
        if t == 'str':
            if op != '+':
                self.err(e.line, f"`{op}` doesn't work on strings (use + to join them)")
            return 'str'
        if op == '%' and t not in ('int', '?'):
            self.err(e.line, "`%` needs ints")
        elif t not in ('int', 'float', '?'):
            self.err(e.line, f"`{op}` needs numbers, not {t}")
        return t

    def bitop(self, e, a, b):
        """& | ^ << >> >>> work on ints. A shift count written as a number must be 0 to 63."""
        op = e.op
        for t in (a, b):
            if t == 'bool' and op in ('&', '|'):
                self.err(e.line, f"`{op}` works on ints, not bool (for true/false logic, use `{'and' if op == '&' else 'or'}`)")
                return 'int'
            if not compat(t, 'int'):
                self.err(e.line, f"`{op}` works on ints, not {t}")
                return 'int'
        n = const_int(e.r)
        if op in SHIFTS and n is not None and not 0 <= n <= 63:
            self.err(e.line, f"can't shift by {n}: the count must be 0 to 63")
        return 'int'

    def check_serve(self, e):
        """serve(port, handler), serve(port, handler, app) or serve(port, handler, &app):
        read-only app state is shared by all threads; `mut` state is serialized."""
        if len(e.args) not in (2, 3):
            self.err(e.line, "http.serve(port, handler) or http.serve(port, handler, app)")
            return 'void'
        if not compat(self.expr(e.args[0]), 'int'):
            self.err(e.line, "serve(): the port must be an int")
        h = e.args[1]
        f = self.fns.get(h.name) if h.kind == 'name' else None
        if f is None:
            self.err(e.line, "serve(): the second argument must be the name of a handler function")
            return 'void'
        want = 1 if len(e.args) == 2 else 2
        if len(f.params) != want or f.params[0].pty != 'http.Request' or f.params[0].mode != 'let' \
                or f.ret != 'http.Response':
            shape = "fn handler(req: http.Request) http.Response" if want == 1 else \
                "fn handler(req: http.Request, app: App) http.Response  (or app: mut App)"
            self.err(e.line, f"serve(): `{h.name}` must look like `{shape}`")
            return 'void'
        e.handler = f
        if want == 2:
            p, a = f.params[1], e.args[2]
            if p.mode == 'inout':
                if a.kind != 'ref':
                    self.err(e.line, f"`{h.name}` changes the app state, so pass it with `&`; requests then run one at a time")
                    return 'void'
                t = self.place_type(a.place)
                self.write_place(a.place, e.line, is_assign=False)
            else:
                if a.kind == 'ref':
                    self.err(e.line, f"`{h.name}` only reads the app state, so pass it without `&`")
                    return 'void'
                t = self.expr(a, p.pty)
            if not compat(t, p.pty):
                self.err(e.line, f"serve(): the app state should be {p.pty}, not {t}")
        return 'void'

    def call(self, e, expected):
        if e.fn == 'http.serve':
            return self.check_serve(e)
        local = self.find(getattr(e, 'local', e.fn))
        if local is not None and (is_fn(local.ty) or (e.fn not in self.fns and e.fn not in BUILTINS)):
            # f(x) where f is a variable holding a function
            e.kind, e.callee = 'callv', N('name', e.line, name=local.name)
            return self.call_value(e, expected)
        if e.fn in self.fns:
            f = self.fns[e.fn]
            modes = [p.mode for p in f.params]
            ptypes = [p.pty for p in f.params]
            ret = f.ret
        elif e.fn in BUILTINS:
            e.expected = expected
            modes = BUILTINS[e.fn] or ['let'] * len(e.args)
            spec = STD_FNS.get(e.fn) or STR_FNS.get(e.fn) or {'db.query_into': (['db.Db', 'str', '[str]', '?'],)}.get(e.fn)
            ptypes = spec[0] if spec and len(spec[0]) == len(e.args) else None   # expected types flow into `[]`
            ret = None
        else:
            self.err(e.line, f"unknown function `{e.fn}`")
            for a in e.args:
                if a.kind != 'ref':
                    self.expr(a)
            return '?'
        return self.check_args(e, e.fn, modes, ptypes, ret)

    def check_lambda(self, e, expected):
        """fn(x) x * k: parameter types (and modes) come from the annotations or, when left
        out, from the function type the context expects."""
        want = fn_parts(expected) if expected and is_fn(expected) else None
        if want and len(want[0]) != len(e.params):
            self.err(e.line, f"this function takes {len(e.params)} parameter(s), but it should take {len(want[0])} "
                             f"here ({expected})")
            return expected
        params = []
        for i, p in enumerate(e.params):
            if p.pty is None and want is None:
                self.err(e.line, f"can't tell the type of parameter `{p.name}`; write `fn({p.name}: int) ...`, "
                                 f"or give the variable a type, e.g. `f: fn(int) int = ...`")
                return '?'
            pty = p.pty if p.pty is not None else want[1][i]
            mode = p.mode if p.mode is not None else want[0][i]
            if want and (pty != want[1][i] or mode != want[0][i]):
                self.err(e.line, f"parameter `{p.name}` should be {fn_type([want[0][i]], [want[1][i]], 'void')[3:-1]} here")
            self.note_type(pty, p.line)
            p.pty, p.mode = pty, mode
            params.append((p.name, mode, pty, p.line))
        ret = want[2] if want else None
        ret = self.check_closure(e, params, ret, expr=e.body)
        t = fn_type([p[1] for p in params], [p[2] for p in params], ret)
        self.note_type(t, e.line)
        return t

    def check_closure(self, node, params, ret, body=None, expr=None, name=None, self_type=None):
        """Checks a nested fn (body = statements) or a lambda (expr = its one expression) as
        its own function. Names from outside become captures: read-only copies taken when
        the closure is created, which is why creating it counts as reading them. Returns the
        result type (inferred from the expression when ret is None)."""
        class B:
            pass
        b = B()
        b.depth, b.proxies, b.captures = len(self.scopes), {}, []
        saved = (self.fn, self.moved, self.logs, self.in_spawn, self.loop_depth, self.iterating, self.matching)
        self.barriers.append(b)
        self.scopes.append({})
        fake = B()
        fake.name, fake.ret = name or 'this function', ret if ret is not None else '?'
        self.fn = fake
        self.moved, self.logs, self.in_spawn, self.loop_depth, self.iterating, self.matching = set(), [], 0, 0, [], []
        for pname, mode, pty, line in params:
            self.declare(pname, pty, mode != 'let', 'param' if mode == 'let' else mode, line)
        if name:
            self.declare(name, self_type, False, 'fnself', node.line)    # recursion: calls itself
        if expr is not None:
            t = self.expr(expr, ret if ret not in (None, 'void', '?') else None)
            if ret is None or ret == '?':
                ret = t
            elif ret != 'void' and not compat(t, ret):
                self.err(node.line, f"this function should return {ret}, not {t}")
        else:
            self.block(body, new_scope=False)
            if ret != 'void' and not always_returns(body):
                self.err(node.line, f"function `{name}` must end with a `return`")
        self.scopes.pop()
        self.barriers.pop()
        self.fn, self.moved, self.logs, self.in_spawn, self.loop_depth, self.iterating, self.matching = saved
        node.captures = [(cname, outer.ty) for cname, outer in b.captures]
        node.ret_ty = ret
        for cname, outer in b.captures:
            if outer.ty in ('[?]', '{?:?}'):
                self.err(node.line, f"`{cname}` is captured before its type is known; give it a type, e.g. `{cname}: [int] = []`")
            self.read(outer, node.line)
        return ret

    def call_value(self, e, expected):
        """Calling a function value: f(x), fs[i](x), s.handler(req), make()(x)."""
        t = self.expr(e.callee)
        name = show(e.callee)
        if t == '?':
            for a in e.args:
                if a.kind != 'ref':
                    self.expr(a)
            return '?'
        if not is_fn(t):
            self.err(e.line, f"`{name}` is {'an' if t[0] in 'aeiou' else 'a'} {t}, not a function")
            for a in e.args:
                if a.kind != 'ref':
                    self.expr(a)
            return '?'
        modes, ptypes, ret = fn_parts(t)
        e.fnty = t
        # the function being called is also "passed": a `&` argument can't overlap it
        callee_path = place_path(e.callee)
        extra = [(-1, callee_path, False, e.callee)] if callee_path else []
        return self.check_args(e, name, modes, ptypes, ret, extra)

    def check_args(self, e, fname, modes, ptypes, ret, extra_paths=()):
        if len(modes) != len(e.args):
            self.err(e.line, f"`{fname}` takes {len(modes)} argument(s), got {len(e.args)}")
            return ret or '?'
        e.modes = modes
        paths, moves, atypes = list(extra_paths), [], []
        for i, (m, a) in enumerate(zip(modes, e.args)):
            want = ptypes[i] if ptypes else None
            cf = getattr(e, 'fn', None)
            if cf in TASK_FNS:
                want = self.task_arg_want(cf, i, atypes)
            if m == 'inout':
                if a.kind != 'ref':
                    self.err(a.line, f"argument {i + 1} of `{fname}` is `mut`: write `&{show(a) if place_path(a) else '...'}` so the change is visible here")
                    atypes.append(self.expr(a))
                    continue
                t = self.place_type(a.place)
                a.ty = t
                self.write_place(a.place, a.line, is_assign=False)
                paths.append((i, place_path(a.place), True, a.place))
            else:
                if a.kind == 'ref':
                    self.err(a.line, f"argument {i + 1} of `{fname}` isn't `mut`, so don't pass it with `&`")
                    atypes.append('?')
                    continue
                if getattr(e, 'fn', None) == 'push' and i == 1 and atypes and is_arr(atypes[0]):
                    want = elem(atypes[0])
                if getattr(e, 'fn', None) in ('map', 'filter', 'sort_by') and i == 1 and atypes and is_arr(atypes[0]):
                    # the function's parameter type comes from the array; `?` = its result is inferred
                    want = 'fn(' + elem(atypes[0]) + ')' + ('bool' if e.fn == 'filter' else '?')
                t = self.expr(a, want)
                p = place_path(a)
                is_move = m == 'sink' and a.kind == 'name' and self.owns_heap(t)
                if is_move:
                    v = self.lookup(a.name, a.line)
                    if v is None:
                        is_move = False
                    elif v.kind == 'inout':
                        self.err(a.line, f"can't give away `mut` parameter `{v.name}` (it belongs to the caller); pass `copy({v.name})`")
                    elif v.kind in ('loop', 'param'):
                        is_move = False      # borrowed (a loop variable or read-only parameter): copied, not moved
                    else:
                        moves.append((v, a.line))
                if p:
                    paths.append((i, p, is_move, a))
            atypes.append(t)
            if want and not compat(t, want):
                self.err(a.line, f"argument {i + 1} of `{fname}` should be {want}, not {t}")
            if t == 'void':
                self.err(a.line, "this expression has no value")
        # exclusivity: a mutable (or moved) argument must not overlap any other argument
        for i, p, excl, a in paths:
            if not excl:
                continue
            for j, q, excl2, b in paths:
                if j != i and overlaps(p, q) and (not excl2 or j > i):
                    what = f"`&{show(a)}` can be changed" if modes[i] == 'inout' else f"`{show(a)}` is given away"
                    also = f"is also passed (argument {j + 1})" if j >= 0 else "is the function being called"
                    self.err(e.line, f"`{fname}` would see the same value twice: {what}, but `{show(b)}` {also}")
        for v, line in moves:
            self.access(v, 'w', line)
            self.moved.add(v)
            if getattr(e, 'fn', None) == 'push':
                self.pushed.add(v)          # only changes how the "is gone" error reads
        if ret is not None:
            return ret
        return self.builtin_type(e, atypes)

    def json_ok(self, t, seen=()):
        if t in ('int', 'float', 'bool', 'str', '?'):
            return True
        if is_arr(t):
            return self.json_ok(elem(t), seen)
        if is_map(t):
            return self.json_ok(map_kv(t)[1], seen)
        if t in self.structs:
            if self.structs[t].kind == 'enum':
                return False
            return t in seen or all(self.json_ok(ft, seen + (t,)) for _, ft in self.structs[t].fields)
        return False

    def owns_heap(self, t):
        """Only values holding heap data can be handed over; numbers and plain structs just copy."""
        if t == '?' or is_heap(t):
            return True
        return (t in self.structs or is_tuple(t)) and any(self.owns_heap(ft) for _, ft in self.fields_of(t))

    def task_arg_want(self, f, i, atypes):
        """Expected argument types for the task builtins (they flow into lambdas and `[]`)."""
        if f in ('task.spawn', 'task.blocking') and i == 0:
            return 'fn()?'
        if f in ('task.channel', 'task.sleep') and i == 0:
            return 'int'
        if f == 'task.recv_timeout' and i == 2:
            return 'int'
        if f == 'task.select':                  # select(chans, &x, ms): chans is [chan[T]], x is T
            if i == 2:
                return 'int'
            if i == 1 and atypes and is_arr(atypes[0]) and is_handle(elem(atypes[0])):
                return handle_parts(elem(atypes[0]))[1]
            return None
        if i >= 1 and atypes and is_handle(atypes[0]):
            inner = handle_parts(atypes[0])[1]
            if f in ('task.send', 'task.set', 'task.next', 'task.try_recv', 'task.recv_timeout'):
                return inner
            if f == 'task.update':
                return 'fn(mut ' + inner + ')?'
        return None

    def task_type(self, e, at):
        f, line = e.fn, e.line
        kinds = {'task.send': 'chan', 'task.recv': 'chan', 'task.next': 'chan', 'task.try_recv': 'chan',
                 'task.recv_timeout': 'chan', 'task.close': 'chan', 'task.join': 'task', 'task.done': 'task',
                 'task.cancel': 'task', 'task.get': 'shared', 'task.set': 'shared', 'task.update': 'shared'}
        if f in kinds:
            h = at[0]
            if h == '?':
                return '?'
            if not is_handle(h) or handle_parts(h)[0] != kinds[f]:
                self.err(line, f"{f[5:]}() works on a {kinds[f]}[...], not {h}")
                return '?'
            inner = handle_parts(h)[1]
            if f in ('task.recv', 'task.join', 'task.get'):
                return inner
            if f in ('task.next', 'task.try_recv', 'task.recv_timeout', 'task.done'):
                return 'bool'
            if f == 'task.update':
                fv = at[1]
                if fv == '?':
                    return '?'
                if not is_fn(fv) or fn_parts(fv)[:2] != (['inout'], [inner]):
                    self.err(line, f"update() takes a function of one `mut {inner}`, e.g. `s.update(fn(v: mut {inner}) ...)`")
                    return '?'
                return fn_parts(fv)[2]
            return 'void'
        if f == 'task.spawn':
            fv = at[0]
            if fv == '?':
                return '?'
            if not is_fn(fv) or fn_parts(fv)[1]:
                self.err(line, f"task.spawn() takes a function with no parameters, e.g. `task.spawn(fn() work(x))`, not {fv}")
                return '?'
            t = 'task[' + fn_parts(fv)[2] + ']'
            self.note_type(t, line)
            return t
        if f == 'task.select':
            cs = at[0]
            if cs != '?' and not (is_arr(cs) and elem(cs).startswith('chan[')):
                self.err(line, f"task.select(chans, &x, ms) needs an array of channels, not {cs}")
            return 'int'
        if f == 'task.blocking':
            fv = at[0]
            if fv == '?':
                return '?'
            if not is_fn(fv) or fn_parts(fv)[1]:
                self.err(line, f"task.blocking() takes a function with no parameters, e.g. `task.blocking(fn() slow(x))`, not {fv}")
                return '?'
            return fn_parts(fv)[2]
        if f == 'task.channel':
            want = getattr(e, 'expected', None)
            if want and want.startswith('chan['):
                return want
            self.err(line, "give the channel a type, e.g. `ch: chan[int] = task.channel(100)`")
            return '?'
        if f == 'task.shared':
            if at[0] in ('?', 'void'):
                return '?'
            t = 'shared[' + at[0] + ']'
            self.note_type(t, line)
            return t
        return 'void'       # yield_now, sleep

    def builtin_type(self, e, at):
        f = e.fn
        if f in TASK_FNS:
            return self.task_type(e, at)
        if f == 'print':
            return 'void'
        if f == 'len':
            if at[0] not in ('?', 'str') and not is_arr(at[0]) and not is_map(at[0]) and not at[0].startswith('chan['):
                self.err(e.line, f"len() needs a str, array, map, or channel, not {at[0]}")
            return 'int'
        if f in ('get', 'remove', 'keys', 'values'):
            if at[0] == '?':
                return '?'
            if not is_map(at[0]):
                self.err(e.line, f"{f}() works on maps, not {at[0]}")
                return '?'
            kt, vt = map_kv(at[0])
            if f in ('get', 'remove') and not compat(at[1], kt):
                self.err(e.line, f"{f}(): the key should be {kt}, not {at[1]}")
            if f == 'get':
                if not compat(at[2], vt):
                    self.err(e.line, f"get(): the default should be {vt}, not {at[2]}")
                return vt
            if f == 'remove':
                return 'void'
            out = '[' + (kt if f == 'keys' else vt) + ']'
            self.note_type(out, e.line)
            return out
        if f in STD_FNS:              # argument types were checked with the call (check_args)
            want, ret, _ = STD_FNS[f]
            if ret != 'void':
                self.note_type(ret, e.line)
            return ret
        if f == 'json.encode':
            if not self.json_ok(at[0]):
                self.err(e.line, f"json.encode can't handle {at[0]}")
            return 'str'
        if f == 'db.query_into':
            t = at[3]
            row = elem(t) if is_arr(t) else t
            if not compat(at[0], 'db.Db') or not compat(at[1], 'str') or not compat(at[2], '[str]'):
                self.err(e.line, "d.query_into(sql, params, &out): sql is a str, params a [str]")
            if row != '?' and (row not in self.structs or
                               any(ft not in ('int', 'float', 'bool', 'str') for _, ft in self.structs[row].fields)):
                self.err(e.line, f"query_into fills a struct (or array of structs) whose fields are int, float, bool, or str; not {t}")
            return 'int'
        if f == 'json.decode':
            if not compat(at[0], 'str'):
                self.err(e.line, "json.decode(text, &value): text must be a str")
            if not self.json_ok(at[1]):
                self.err(e.line, f"json.decode can't fill a {at[1]}")
            return 'bool'
        if f == 'str':
            if at[0] not in ('int', 'float', 'bool', 'str', '?'):
                self.err(e.line, f"str() converts int, float, bool, or str, not {at[0]}")
            return 'str'
        if f in STR_FNS:              # argument types were checked with the call (check_args)
            want, ret = STR_FNS[f]
            if ret == '[str]':
                self.note_type('[str]', e.line)
            return ret
        if f == 'pop':
            if at[0] != '?' and not is_arr(at[0]):
                self.err(e.line, f"pop() needs an array, not {at[0]}")
                return '?'
            return elem(at[0]) if at[0] != '?' else '?'
        if f in ('map', 'filter', 'sort_by'):
            xs, fv = at
            if xs == '?' or fv == '?':
                return '?'
            if not is_arr(xs) or not is_fn(fv):
                self.err(e.line, f"{f}(xs, f) needs an array and a function, not {xs} and {fv}")
                return '?'
            modes, types, ret = fn_parts(fv)
            if len(types) != 1 or modes[0] != 'let' or types[0] != elem(xs):
                self.err(e.line, f"{f}(): the function should take one {elem(xs)}")
                return '?'
            if f == 'map':
                if ret == 'void':
                    self.err(e.line, "map(): the function must return a value")
                    return '?'
                out = '[' + ret + ']'
                self.note_type(out, e.line)
                return out
            if f == 'filter' and ret != 'bool':
                self.err(e.line, f"filter(): the function should return bool, not {ret}")
            if f == 'sort_by' and ret not in ('int', 'float', 'str'):
                self.err(e.line, f"sort_by(): the function should return an int, float, or str to sort by, not {ret}")
            return xs
        if f == 'is_null':
            if not compat(at[0], 'ptr'):
                self.err(e.line, f"is_null() needs a ptr, not {at[0]}")
            return 'bool'
        if f == 'chr':
            if not compat(at[0], 'int'):
                self.err(e.line, "chr() needs an int (a byte value 0-255)")
            return 'str'
        if f == 'push' and at[0] == '[?]':
            v = self.find(e.args[0].place.name) if e.args[0].kind == 'ref' and e.args[0].place.kind == 'name' else None
            if v is not None and getattr(v, 'pending', None) is not None and at[1] not in ('?', 'void'):
                v.pending.inferred = '[' + at[1] + ']'
            return 'void'
        if f == 'push':
            if at[0] != '?' and not is_arr(at[0]):     # (the element type was checked with the call)
                self.err(e.line, f"push() needs an array, not {at[0]}")
            return 'void'
        if f == 'abs':
            if at[0] not in ('int', 'float', '?'):
                self.err(e.line, "abs() needs a number")
            return at[0]
        if f in ('min', 'max'):
            if not compat(at[0], at[1]) or at[0] not in ('int', 'float', '?'):
                self.err(e.line, f"{f}() needs two numbers of the same type")
            return at[0] if at[0] != '?' else at[1]
        if f == 'copy':
            return at[0]
        if f in ('float', 'sqrt'):
            want = 'int' if f == 'float' else 'float'
            if not compat(at[0], want):
                self.err(e.line, f"{f}() needs {'an' if want == 'int' else 'a'} {want}")
            return 'float'
        if f == 'int':
            if not compat(at[0], 'float'):
                self.err(e.line, "int() needs a float")
            return 'int'
        return '?'
