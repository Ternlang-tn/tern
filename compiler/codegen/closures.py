# Part of ternc, the Tern compiler. See compiler/__init__.py for the layout.
from ..ast import N
from ..types import *  # noqa: F401,F403
from .names import *  # noqa: F401,F403


class ClosuresMixin:
    """Function values. A closure is a heap block (see runtime/fn.h) holding its code and
    copies of what it captured; its body becomes a C function `tn_lamN(self, params...)`
    that reads captures from the block. A named function used as a value is an immortal
    block whose code is a thunk calling the function."""

    def closure(self, node, params, ret, body, fx_outer, cx, self_name=None):
        """Emit the lifted function for a lambda / nested fn and return C code creating it."""
        self.n_closures += 1
        n = self.n_closures
        env, code = f"tern_clo{n}", f"tn_lam{n}"
        node.code_name = code
        self.closure_names.append((code, getattr(self, 'cur_fn_name', '')))
        caps = node.captures
        fields = ''.join(f" {self.ctype(t)} {cf(name)};" for name, t in caps)
        self.closure_protos.append(f"typedef struct {{ tern_fnv h;{fields} }} {env};")
        # the lifted body: captures are borrowed from the block for the whole call
        fx = FnCtx(self)
        for name, t in caps:
            fx.declare(name, t, f"E->{cf(name)}", False)
        sig = [f"tern_fnv* self_"]
        for name, mode, pty in params:
            ct = self.ctype(pty)
            if mode == 'inout':
                sig.append(f"{ct}* {name}_p")
                fx.declare(name, pty, f"(*{name}_p)", False)
            else:
                sig.append(f"{ct} {name}_p")
                fx.declare(name, pty, f"{name}_p", mode == 'sink' and self.is_rc(pty))
        if self_name:
            fx.declare(self_name, node.ty, "self_", False).known_code = code
        cret = 'void' if ret == 'void' else self.ctype(ret)
        proto = f"static {cret} {code}({', '.join(sig)})"
        self.closure_protos.append(proto + ';')
        lines = [f"    {env}* E = ({env}*)self_; (void)E;"]
        self.stmts(body, fx, lines, 1)
        self.release_scope(fx.scopes[0], lines, 1)
        if ret != 'void':
            lines.append("    __builtin_unreachable();")
        drop = 'NULL'
        rc_caps = [(name, t) for name, t in caps if self.is_rc(t)]
        if rc_caps:
            drop = f"{code}_drop"
            rel = ' '.join(f"rl_{mangle(t)}(E->{cf(name)});" for name, t in reversed(rc_caps))
            self.closure_protos.append(f"static void {drop}(tern_fnv* f) {{ {env}* E = ({env}*)f; {rel} }}")
        self.closure_defs.append(proto + " {\n" + '\n'.join(lines) + "\n}\n")
        # creation: copy each capture into the block (a retain for heap values)
        tmp = self.tmp('_f')
        cx.pre.append(f"{env}* {tmp} = ({env}*)tern_fn_new(sizeof({env}), (void*){code}, {drop});")
        for name, t in caps:
            cx.pre.append(f"{tmp}->{cf(name)} = {self.own(cx, fx_outer.lookup(name).lv, False, t)};")
        return f"((tern_fnv*){tmp})", True

    def lambda_body(self, e):
        """A lambda's one expression as statements: `return expr`, or just `expr` for no result."""
        if e.ret_ty == 'void':
            return [N('exprstmt', e.line, expr=e.body)]
        r = N('return', e.line, expr=e.body)
        return [r]

    def fn_value(self, name):
        """The immortal function value for a named function (created in tern_init_lits)."""
        if name not in self.fn_values:
            f = self.fns[name]
            glob = f"tern_fnlit_{cfn(name)[3:]}"
            sig, args = ["tern_fnv* s_"], []
            for p in f.params:
                ct = self.ctype(p.pty)
                sig.append(f"{ct}* {p.name}_p" if p.mode == 'inout' else f"{ct} {p.name}_p")
                args.append(f"{p.name}_p")
            cret = 'void' if f.ret == 'void' else self.ctype(f.ret)
            call = f"{cfn(name)}({', '.join(args)})"
            self.closure_protos.append(f"static {cret} {cfn(name)}__fv({', '.join(sig)});")
            self.closure_defs.append(f"static {cret} {cfn(name)}__fv({', '.join(sig)}) {{ (void)s_; "
                                     f"{'' if f.ret == 'void' else 'return '}{call}; }}")
            self.closure_protos.append(f"static tern_fnv* {glob};")
            self.fn_values[name] = glob
        return self.fn_values[name]

    def known_code(self, e, cx):
        """The C function a function-value expression is known to run, when the compiler can
        tell (a lambda written right there, a local that is never reassigned, a named
        function): the call is then direct, and LLVM can inline it like any other call."""
        if e.kind == 'lambda':
            return getattr(e, 'code_name', None)
        if e.kind == 'name' and getattr(e, 'fnval', None):
            return None
        if e.kind == 'name':
            return getattr(cx.fx.lookup(e.name), 'known_code', None)
        return None

    def assigned_names(self, body):
        """Names assigned to, or passed as `&name`, anywhere in a function (and its closures)."""
        out = set()

        def walk(x):
            if isinstance(x, N):
                if x.kind == 'assign' and x.target.kind == 'name':
                    out.add(x.target.name)
                if x.kind == 'ref' and x.place.kind == 'name':
                    out.add(x.place.name)
                for v in x.__dict__.values():
                    walk(v)
            elif isinstance(x, (list, tuple)):
                for y in x:
                    walk(y)
            elif isinstance(x, dict):
                for y in x.values():
                    walk(y)
        walk(body)
        return out

    def call_value(self, e, cx):
        """f(x) on a function value: through its code pointer, passing the block as `self`."""
        t = e.fnty
        modes, types, ret = fn_parts(t)
        if e.callee.kind == 'name' and getattr(e.callee, 'fnval', None):     # a named function: call it
            args, writeback = self.lower_args(list(zip(modes, types)), e.args, cx)
            return self.emit_call(f"{cfn(e.callee.fnval)}({', '.join(args)})", ret, writeback, cx)
        f = self.borrow(cx, *self.expr(e.callee, cx), t)
        fv = self.tmp('_fv')
        cx.pre.append(f"tern_fnv* {fv} = {f};")
        args, writeback = self.lower_args(list(zip(modes, types)), e.args, cx)
        known = self.known_code(e.callee, cx)
        target = known or f"(({mangle(t)}_code)tern_fn_code({fv}, {self.ln(e.line)}))"
        return self.emit_call(f"{target}({', '.join([fv] + args)})", ret, writeback, cx)

    def elem_read(self, arr, i, t):
        """C expression reading element i of array arr (of array type t), borrowed."""
        return f"Ab_bit({arr}, {i})" if t == '[bool]' else self.dec(f"{arr}->data[{i}]", elem(t))

    def hof(self, e, cx):
        """map / filter / sort_by: loops calling the function value on each element."""
        f = e.fn
        xt, ft = e.args[0].ty, e.args[1].ty
        et = elem(xt)
        xs = self.borrow(cx, *self.expr(e.args[0], cx), xt)
        fv = self.borrow(cx, *self.expr(e.args[1], cx), ft)
        fa = e.args[1]
        if fa.kind == 'name' and getattr(fa, 'fnval', None):
            code = f"{cfn(fa.fnval)}__fv"
        else:
            code = self.known_code(fa, cx) or f"(({mangle(ft)}_code)tern_fn_code({fv}, {self.ln(e.line)}))"
        _, _, rt = fn_parts(ft)
        out, i, n = self.tmp('_o'), self.tmp('_i'), self.tmp('_n')
        cx.pre.append(f"int64_t {n} = {xs}->len;")
        if f == 'map':
            ot = e.ty
            cx.pre.append(f"{self.ctype(ot)} {out} = {mangle(ot)}_new({n});")
            cx.pre.append(f"for (int64_t {i} = 0; {i} < {n}; {i}++) "
                          f"{mangle(ot)}_push(&{out}, {code}({fv}, {self.elem_read(xs, i, xt)}));")
            return out, True
        if f == 'filter':
            v = self.tmp('_v')
            keep = f"rt_{mangle(et)}({v}); " if self.is_rc(et) else ""
            cx.pre.append(f"{self.ctype(xt)} {out} = {mangle(xt)}_new(0);")
            cx.pre.append(f"for (int64_t {i} = 0; {i} < {n}; {i}++) {{ {self.ctype(et)} {v} = {self.elem_read(xs, i, xt)}; "
                          f"if ({code}({fv}, {v})) {{ {keep}{mangle(xt)}_push(&{out}, {v}); }} }}")
            return out, True
        kt = rt
        if kt in ('int', 'float'):
            # numbers: keys once into a flat array, stable radix sort, then gather
            keys, order, v = self.tmp('_ks'), self.tmp('_ord'), self.tmp('_v')
            keep = f"rt_{mangle(et)}({v}); " if self.is_rc(et) else ""
            cx.pre += [
                f"uint64_t* {keys} = tern_tmp_alloc(sizeof(uint64_t) * (size_t)({n} + 1));",
                f"for (int64_t {i} = 0; {i} < {n}; {i}++) {keys}[{i}] = tern_key_{kt}({code}({fv}, {self.elem_read(xs, i, xt)}));",
                f"uint32_t* {order} = tern_sort_order({keys}, {n});",
                f"{self.ctype(xt)} {out} = {mangle(xt)}_new({n});",
                f"for (int64_t {i} = 0; {i} < {n}; {i}++) {{ {self.ctype(et)} {v} = {self.elem_read(xs, f'{order}[{i}]', xt)}; "
                f"{keep}{mangle(xt)}_push(&{out}, {v}); }}",
                f"tern_tmp_free({order}, sizeof(uint32_t) * (size_t)({n} + 1));",
            ]
            return out, True
        # strings: every key once, stable merge sort of the indices, then gather
        keys, idx, tmp, w, a, b, m, j, k = (self.tmp(p) for p in ('_ks', '_ix', '_tx', '_w', '_a', '_b', '_m', '_j', '_k'))
        less = f"(str_cmp({keys}[{idx}[{b}]], {keys}[{idx}[{a}]]) < 0)" if kt == 'str' else f"({keys}[{idx}[{b}]] < {keys}[{idx}[{a}]])"
        v = self.tmp('_v')
        keep = f"rt_{mangle(et)}({v}); " if self.is_rc(et) else ""
        cx.pre += [
            f"{self.ctype(kt)}* {keys} = malloc(sizeof({self.ctype(kt)}) * ({n} + 1));",
            f"int64_t* {idx} = malloc(sizeof(int64_t) * ({n} + 1)); int64_t* {tmp} = malloc(sizeof(int64_t) * ({n} + 1));",
            f"for (int64_t {i} = 0; {i} < {n}; {i}++) {{ {keys}[{i}] = {code}({fv}, {self.elem_read(xs, i, xt)}); {idx}[{i}] = {i}; }}",
            f"for (int64_t {w} = 1; {w} < {n}; {w} *= 2) {{",
            f"  for (int64_t {j} = 0; {j} < {n}; {j} += 2 * {w}) {{",
            f"    int64_t {a} = {j}, {m} = {j} + {w} < {n} ? {j} + {w} : {n}, {b} = {m}, "
            f"_e{k} = {j} + 2 * {w} < {n} ? {j} + 2 * {w} : {n}, {k} = {j};",
            f"    while ({a} < {m} && {b} < _e{k}) {tmp}[{k}++] = {less} ? {idx}[{b}++] : {idx}[{a}++];",
            f"    while ({a} < {m}) {tmp}[{k}++] = {idx}[{a}++];",
            f"    while ({b} < _e{k}) {tmp}[{k}++] = {idx}[{b}++];",
            f"  }}",
            f"  int64_t* _sw{k} = {idx}; {idx} = {tmp}; {tmp} = _sw{k};",
            f"}}",
            f"{self.ctype(xt)} {out} = {mangle(xt)}_new({n});",
            f"for (int64_t {i} = 0; {i} < {n}; {i}++) {{ {self.ctype(et)} {v} = {self.elem_read(xs, f'{idx}[{i}]', xt)}; "
            f"{keep}{mangle(xt)}_push(&{out}, {v}); }}",
        ]
        if kt == 'str':
            cx.pre.append(f"for (int64_t {i} = 0; {i} < {n}; {i}++) rl_s({keys}[{i}]);")
        cx.pre.append(f"free({keys}); free({idx}); free({tmp});")
        return out, True
