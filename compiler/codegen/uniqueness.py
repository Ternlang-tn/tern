# Part of ternc, the Tern compiler. See compiler/__init__.py for the layout.
import os

from ..ast import N
from ..errors import CompileError
from ..types import *  # noqa: F401,F403
from .names import *  # noqa: F401,F403

class UniquenessMixin:
    """Static uniqueness: proving arrays are never shared so copy-on-write checks vanish."""

    def analyze_uniqueness(self):
        # C functions (extern) only see an array's data during the call: they can't keep
        # it or change its length, so their array parameters count as non-escaping
        self.noesc = {(f.name, p.name): True for f in self.fns.values() for p in f.params
                      if is_arr(p.pty) and p.mode in ('let', 'inout')}
        changed = True
        while changed:
            changed = False
            for f in self.bodies():
                names = {p.name for p in f.params if self.noesc.get((f.name, p.name))}
                for n in self.escaping_uses(f.body, names):
                    self.noesc[(f.name, n)] = False
                    changed = True
        self.lenkeep = {k: v for k, v in self.noesc.items()}
        changed = True
        while changed:
            changed = False
            for f in self.bodies():
                for p in f.params:
                    key = (f.name, p.name)
                    if self.lenkeep.get(key) and p.name in self.length_changers(f.body):
                        self.lenkeep[key] = False
                        changed = True
        self.u_variant = {f.name for f in self.bodies()
                          if any(p.mode == 'inout' and self.noesc.get((f.name, p.name)) for p in f.params)}

    def escaping_uses(self, body, names):
        bad = set()

        def walk(e):
            k = e.kind
            if k == 'name':
                if e.name in names:
                    bad.add(e.name)
            elif k == 'index':
                if e.obj.kind != 'name':
                    walk(e.obj)
                walk(e.idx)
            elif k == 'field':
                walk(e.obj)
            elif k == 'bin':
                walk(e.l)
                walk(e.r)
            elif k in ('neg', 'not', 'bnot'):
                walk(e.e)
            elif k == 'ifexpr':
                walk(e.cond)
                walk(e.then)
                walk(e.els)
            elif k == 'array':
                for x in e.items:
                    walk(x)
            elif k == 'fill':
                walk(e.v)
                walk(e.n)
            elif k == 'new':
                for x in e.fields.values():
                    walk(x)
            elif k == 'variant':                  # an array stored into an enum value escapes
                for x in e.args + list(e.kw.values()):
                    walk(x)
            elif k == 'map':
                for key, val in e.items:
                    walk(key)
                    walk(val)
            elif k == 'lambda':                   # a closure keeps its own copy of what it captures
                for name, _ in getattr(e, 'captures', []):
                    if name in names:
                        bad.add(name)
            elif k == 'callv':                    # calling a function value: its parameters are unknown
                walk(e.callee)
                for a in e.args:
                    if a.kind == 'ref' and a.place.kind == 'name':
                        if a.place.name in names:
                            bad.add(a.place.name)
                    elif a.kind == 'ref':
                        place(a.place)
                    else:
                        walk(a)
            elif k == 'call':
                callee = self.fns.get(e.fn)
                for n, a in enumerate(e.args):
                    whole_ref = a.kind == 'ref' and a.place.kind == 'name'
                    if a.kind == 'ref':
                        if whole_ref:
                            ok = (e.fn == 'push' and n == 0) or (
                                callee is not None and self.noesc.get((e.fn, callee.params[n].name)))
                            if not ok and a.place.name in names:
                                bad.add(a.place.name)
                        else:
                            place(a.place)
                    elif a.kind == 'name' and (e.fn in ('len', 'print') or (
                            callee is not None and callee.params[n].mode == 'let'
                            and self.noesc.get((e.fn, callee.params[n].name)))):
                        pass
                    else:
                        walk(a)

        def place(e):
            while e.kind in ('field', 'index'):
                if e.kind == 'index':
                    walk(e.idx)
                e = e.obj

        def stmts(ss):
            for st in ss:
                k = st.kind
                if k == 'decl':
                    walk(st.expr)
                    if st.name in names and not getattr(st, 'static_unique_cand', False):
                        bad.add(st.name)          # shadowed: keep it simple, give up
                elif k == 'assign':
                    walk(st.expr)
                    if st.target.kind == 'name':
                        if st.target.name in names:
                            bad.add(st.target.name)
                    else:
                        place(st.target)
                elif k == 'if':
                    walk(st.cond)
                    stmts(st.then)
                    stmts(st.els)
                elif k == 'while':
                    walk(st.cond)
                    stmts(st.body)
                elif k == 'for':
                    walk(st.lo)
                    walk(st.hi)
                    if st.var in names:
                        bad.add(st.var)
                    stmts(st.body)
                elif k == 'foreach':
                    if st.iter.kind != 'name':    # looping over a variable only borrows it
                        walk(st.iter)
                    if st.var in names:
                        bad.add(st.var)
                    stmts(st.body)
                elif k in ('return', 'exprstmt'):
                    if st.expr is not None:
                        walk(st.expr)
                elif k == 'scope':
                    for t in st.tasks:
                        if t.kind == 'spawnfor':
                            walk(t.lo)
                            walk(t.hi)
                            if t.var in names:
                                bad.add(t.var)
                        stmts(t.body)
                elif k == 'match':
                    walk(st.subject)
                    for pat, arm in st.arms:
                        if pat[0] == 'variant':
                            bad.update(b for b in pat[3] if b in names)   # shadowed by a binding
                        stmts(arm)
                elif k == 'fndecl':
                    bad.update(name for name, _ in getattr(st, 'captures', []) if name in names)
                    if st.fn.name in names:
                        bad.add(st.fn.name)

        stmts(body)
        return bad

    def static_unique_locals(self, f):
        counts, cands = {}, {}

        def visit(ss, in_task):
            for st in ss:
                for name in ([st.name] if st.kind == 'decl' else [st.var] if st.kind == 'for'
                             else [st.var] + ([st.var2] if st.var2 else []) if st.kind == 'foreach' else []):
                    counts[name] = counts.get(name, 0) + 1
                if st.kind == 'decl' and not in_task and is_arr(st.ty) and st.expr.kind in ('array', 'fill'):
                    cands[st.name] = st
                    st.static_unique_cand = True
                for sub in ('then', 'els', 'body'):
                    if hasattr(st, sub):
                        visit(getattr(st, sub), in_task)
                if st.kind == 'scope':
                    for t in st.tasks:
                        if t.kind == 'spawnfor':
                            counts[t.var] = counts.get(t.var, 0) + 1
                        visit(t.body, True)
                if st.kind == 'match':
                    for pat, arm in st.arms:
                        for b in (pat[3] if pat[0] == 'variant' else []):
                            counts[b] = counts.get(b, 0) + 1
                        visit(arm, in_task)

        visit(f.body, False)
        for p in f.params:
            counts[p.name] = counts.get(p.name, 0) + 1
        names = {n for n in cands if counts[n] == 1}
        names -= self.escaping_uses(f.body, names)
        pushed = self.pushed_names(f.body)
        for n in names:
            cands[n].static_unique = True
            cands[n].fixed_len = n not in pushed

    def pushed_names(self, body):
        return self.length_changers(body)

    def length_changers(self, body):
        """Names passed whole as `&x` to push or to a param that may change its length."""
        out = set()

        def walk(node):
            if isinstance(node, N):
                if node.kind == 'callv':         # a function value may change any `&` array's length
                    out.update(a.place.name for a in node.args if a.kind == 'ref' and a.place.kind == 'name')
                if node.kind == 'call':
                    callee = self.fns.get(node.fn)
                    for n, a in enumerate(node.args):
                        if a.kind == 'ref' and a.place.kind == 'name':
                            keeps = callee is not None and self.lenkeep.get((node.fn, callee.params[n].name))
                            if not keeps:
                                out.add(a.place.name)
                for v in node.__dict__.values():
                    walk(v)
            elif isinstance(node, (list, tuple)):
                for x in node:
                    walk(x)
            elif isinstance(node, dict):
                for x in node.values():
                    walk(x)

        walk(body)
        return out

    def hoistable_arrays(self, body, extra_exprs=()):
        """Names of arrays written element-wise in a loop whose sharing can't change
        inside it: never copied, reassigned, or passed whole. One uniqueness check
        before the loop then covers every write in it."""
        written, whole = set(), set()
        has_scope = False

        def place_write(e):
            path = place_path(e)
            if path is None:
                return
            if path[1] and path[1][0] == '*':
                written.add(path[0])
            elif not path[1]:
                whole.add(path[0])
            walk_place_idx(e)

        def walk_place_idx(e):
            while e.kind in ('field', 'index'):
                if e.kind == 'index':
                    walk(e.idx)
                e = e.obj

        def walk(e):
            k = e.kind
            if k == 'name':
                whole.add(e.name)
            elif k == 'index':
                if e.obj.kind == 'name':
                    pass            # element read: doesn't copy the array
                else:
                    walk(e.obj)
                walk(e.idx)
            elif k == 'field':
                walk(e.obj)
            elif k == 'bin':
                walk(e.l)
                walk(e.r)
            elif k in ('neg', 'not', 'bnot'):
                walk(e.e)
            elif k == 'ifexpr':
                walk(e.cond)
                walk(e.then)
                walk(e.els)
            elif k == 'array':
                for x in e.items:
                    walk(x)
            elif k == 'fill':
                walk(e.v)
                walk(e.n)
            elif k == 'new':
                for x in e.fields.values():
                    walk(x)
            elif k == 'map':
                for key, val in e.items:
                    walk(key)
                    walk(val)
            elif k == 'lambda':
                whole.update(name for name, _ in getattr(e, 'captures', []))
            elif k == 'callv':
                walk(e.callee)
                for a in e.args:
                    if a.kind == 'ref':
                        place_write(a.place)
                    else:
                        walk(a)
            elif k == 'variant':                  # an array stored into an enum value escapes
                for x in e.args + list(e.kw.values()):
                    walk(x)
            elif k == 'call':
                for n, a in enumerate(e.args):
                    if a.kind == 'ref':
                        if e.fn == 'push' and n == 0 and a.place.kind == 'name':
                            written.add(a.place.name)   # push keeps the array unique
                        else:
                            place_write(a.place)
                    elif e.fn == 'len' and a.kind == 'name':
                        pass
                    else:
                        walk(a)

        def stmts(ss):
            nonlocal has_scope
            for st in ss:
                k = st.kind
                if k == 'decl':
                    walk(st.expr)
                elif k == 'assign':
                    walk(st.expr)
                    place_write(st.target)
                elif k == 'if':
                    walk(st.cond)
                    stmts(st.then)
                    stmts(st.els)
                elif k == 'while':
                    walk(st.cond)
                    stmts(st.body)
                elif k == 'for':
                    walk(st.lo)
                    walk(st.hi)
                    stmts(st.body)
                elif k == 'foreach':
                    walk(st.iter)
                    stmts(st.body)
                elif k in ('return', 'exprstmt'):
                    if st.expr is not None:
                        walk(st.expr)
                elif k == 'scope':
                    has_scope = True
                elif k == 'fndecl':
                    whole.update(name for name, _ in getattr(st, 'captures', []))
                elif k == 'match':
                    walk(st.subject)
                    for _, arm in st.arms:
                        stmts(arm)

        stmts(body)
        for e in extra_exprs:
            walk(e)
        return set() if has_scope else written - whole

    def hoist_unique(self, names, fx, lines, pad):
        added = []
        for name in sorted(names):
            v = fx.lookup(name)
            if is_arr(v.ty) and v not in fx.unique:
                lines.append(pad + f"{mangle(v.ty)}_unique(&{v.lv});")
                fx.unique.add(v)
                added.append(v)
        return added
