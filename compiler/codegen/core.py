# Part of ternc, the Tern compiler. See compiler/__init__.py for the layout.
import copy
import os

from .. import astdump
from ..ast import N
from ..errors import CompileError
from ..types import *  # noqa: F401,F403
from .names import *  # noqa: F401,F403
from .typedefs import TypedefsMixin
from .uniqueness import UniquenessMixin
from .stdlib import StdlibMixin
from .ffi import FfiMixin
from .closures import ClosuresMixin
from .asyncgen import AsyncMixin
from .webgen import WebMixin

HERE = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

def untyped(e):
    """An expression as the parser's S-expression, without types (for comparing two trees)."""
    typed, astdump.TYPED = astdump.TYPED, False
    try:
        return astdump.expr(e)
    finally:
        astdump.TYPED = typed


def makes_call(e):
    d = untyped(e)
    return '(call ' in d or '(callv ' in d or '(method ' in d


def inline_runtime(path):
    """The runtime with its `#include "x.h"` files inlined, so the output is one C file."""
    out = []
    for line in open(path).read().split('\n'):
        if line.startswith('#include "'):
            out.append(inline_runtime(os.path.join(os.path.dirname(path), line.split('"')[1])))
        else:
            out.append(line)
    return '\n'.join(out)


class CGen(TypedefsMixin, UniquenessMixin, StdlibMixin, FfiMixin, ClosuresMixin, AsyncMixin, WebMixin):
    """Functions, statements, expressions, ownership (retain/release), and program assembly."""

    def __init__(self, structs, fns, array_types, map_types=()):
        self.structs, self.fns = structs, fns
        self.array_types = array_types
        self.map_types = set(map_types)
        self.tmp_n = 0
        self.env_defs = []
        self.task_protos = []
        self.task_defs = []
        self._rc = {}
        self.lits = {}           # string literal text -> global name
        self.json_enc, self.json_dec = set(), set()
        self.uses_sqlite = False
        self.db_rows = set()       # types filled by db.query_into
        self.uses_db_query = False
        self.uses_http = False
        self.uses_async = False      # tasks / channels / sockets (runtime/async.h)
        self.uses_web = False        # import web (runtime/web.h, codegen/webgen.py)
        self.handle_types = set()    # chan[T], task[T], shared[T] (set by the driver)
        self.ty_descs = set()        # types the async runtime moves around (tern_ty)
        self.run_thunks = {}         # task entry points, per closure type
        self.fn_types = set()        # function types in the program (set by the driver)
        self.closure_defs = []       # lifted closure bodies and their environments
        self.closure_protos = []
        self.fn_values = {}          # named function used as a value -> its immortal block
        self.n_closures = 0
        self.modes = []            # runtime build modes (TERN_PORTABLE, ...), set by the driver
        self.lib = False           # a library (exported functions, no main), set by the driver
        self.file_ix = {}          # source file -> its index in tern_srcfiles
        self.cur_fidx = 0
        self.closure_names = []    # (C name of a lifted closure, the function it is in)
        self.std_mods = set()      # standard-library modules used (TERN_STD_<M> guards optional runtime headers)

    def tmp(self, prefix='_t'):
        self.tmp_n += 1
        return f"{prefix}{self.tmp_n}"

    def uniq(self, name):
        self.tmp_n += 1
        return f"{name}_{self.tmp_n}"

    def ctype(self, t):
        if is_fn(t):
            return 'tern_fnv*'
        if is_handle(t):
            return self.handle_ctype(t)
        return {'int': 'int64_t', 'float': 'double', 'bool': 'bool', 'str': 'Str_t*', 'ptr': 'void*'}.get(t) or \
            (mangle(t) + '_t*' if is_arr(t) or is_map(t) else mangle(t) + '_t')

    def stype(self, t):
        """How a value of type t is stored inside a struct or array: array references are
        compressed to 32-bit offsets into the heap region (see tern_rt.h)."""
        return 'uint32_t' if is_heap(t) else self.ctype(t)

    def dec(self, code, t):
        return f"(({self.ctype(t)})tern_dec({code}))" if is_heap(t) else code

    def enc(self, code, t):
        return f"tern_enc({code})" if is_heap(t) else code

    def compressed(self, e, fx):
        return e.kind in ('field', 'index') and is_heap(self.place_ty(e, fx))

    def is_enum(self, t):
        node = self.structs.get(t)
        return node is not None and node.kind == 'enum'

    def fields_of(self, t):
        """Everything stored by value in struct/enum t; boxed recursive enum fields are arrays."""
        node = self.structs.get(t)
        if node is None:
            return []
        if node.kind != 'enum':
            return node.fields
        return [(f"{v}.{f}", '[' + ft + ']' if (v, f) in node.boxed else ft)
                for v, fs in node.variants for f, ft in fs]

    def is_rc(self, t):
        if is_heap(t):
            return True
        if t in self.structs:
            if t not in self._rc:
                self._rc[t] = False
                self._rc[t] = any(self.is_rc(ft) for _, ft in self.fields_of(t))
            return self._rc[t]
        return False

    # ---- functions
    def len_params(self, f):
        """`mut` array parameters of f's `_u` variant whose length can't change during the call:
        the caller passes the length alongside (like a Rust slice), so after inlining LLVM
        knows it (a literal's length becomes a constant) and can drop bounds checks and unroll."""
        return [p for p in f.params if p.mode == 'inout' and is_arr(p.pty)
                and self.noesc.get((f.name, p.name)) and self.lenkeep.get((f.name, p.name))]

    def fn_sig(self, f, u=False):
        params = []
        for p in f.params:
            ct = self.ctype(p.pty)
            params.append(f"{ct}* {p.name}_p" if p.mode == 'inout' else f"{ct} {p.name}_p")
        if u:
            params += [f"const int64_t {p.name}_len" for p in self.len_params(f)]
        ret = 'void' if f.ret == 'void' else self.ctype(f.ret)
        return f"static {ret} {cfn(f.name)}{'_u' if u else ''}({', '.join(params) or 'void'})"

    def line_mark(self, line):
        """`#line` for debuggers and sanitizers (only with -g: the TERN_DEBUG mode)."""
        if 'TERN_DEBUG' not in self.modes:
            return None
        esc = self.cur_file.replace('\\', '\\\\').replace('"', '\\"')
        return f'#line {line} "{esc}"'

    def ln(self, line):
        """A source line as the runtime gets it: the line, plus the file's index in
        tern_srcfiles times 2^20 (the main file is 0, so its lines are unchanged)."""
        return line | (self.cur_fidx << 20)

    def src_files(self):
        """Source files in order: the main file first, then modules as they were loaded.
        Each is named relative to the main file's directory (std modules as std/x.tn)."""
        files = []
        for node in list(self.fns.values()) + list(self.structs.values()):
            fl = getattr(node, 'file', None)
            if fl and fl not in files:
                files.append(fl)
        main = [getattr(f, 'file', None) for n, f in self.fns.items() if '.' not in n and getattr(f, 'file', None)]
        if main and main[0] in files:
            files.remove(main[0])
            files.insert(0, main[0])
        return files

    def src_name(self, path, main_dir):
        std = os.path.join(HERE, 'std') + os.sep
        a = os.path.abspath(path)
        if a.startswith(std):
            return 'std/' + a[len(std):]
        if a.startswith(main_dir + os.sep):
            return a[len(main_dir) + 1:]
        return os.path.basename(a)

    def gen_fn(self, f, u=False):
        self.cur_file = os.path.abspath(getattr(f, 'file', None) or getattr(self, 'main_path', None) or '')
        self.cur_fidx = self.file_ix.get(getattr(f, 'file', None), 0)
        self.cur_fn_name = f.name
        self.cur_assigned = self.assigned_names(f.body)
        fx = FnCtx(self)
        fixed = {p.name for p in self.len_params(f)} if u else set()
        for p in f.params:
            if p.mode == 'inout':
                v = fx.declare(p.name, p.pty, f"(*{p.name}_p)", False)
                if u and self.noesc.get((f.name, p.name)):
                    fx.unique.add(v)
                if p.name in fixed:
                    v.len_expr = f"{p.name}_len"
            else:
                fx.declare(p.name, p.pty, f"{p.name}_p", p.mode == 'sink' and self.is_rc(p.pty))
        lines = []
        self.stmts(f.body, fx, lines, 1)
        self.release_scope(fx.scopes[0], lines, 1)
        if f.ret != 'void':
            lines.append("    __builtin_unreachable();")
        mark = self.line_mark(f.line)
        return (mark + '\n' if mark else '') + self.fn_sig(f, u) + " {\n" + '\n'.join(lines) + "\n}\n"

    def release_scope(self, scope, lines, ind):
        for v in reversed(scope):
            if v.owned:
                lines.append('    ' * ind + f"rl_{mangle(v.ty)}({v.lv});")

    def block(self, stmts, fx, lines, ind, pre_decls=()):
        fx.scopes.append([])
        for name, ty, lv, *owned in pre_decls:
            fx.declare(name, ty, lv, bool(owned and owned[0]))
        self.stmts(stmts, fx, lines, ind)
        self.release_scope(fx.scopes.pop(), lines, ind)

    def stmts(self, stmts, fx, lines, ind):
        for st in stmts:
            mark = self.line_mark(st.line)
            if mark:
                lines.append(mark)
            self.stmt(st, fx, lines, ind)

    def index_once(self, st, cx):
        """`xs[f()] += 1` is parsed as `xs[f()] = xs[f()] + 1`. When an index in the target makes a
        call, compute it once, before the right side, and use that value to read and to write."""
        if st.expr.kind != 'bin' or untyped(st.expr.l) != untyped(st.target):
            return st
        chain, e = [], st.target
        while e.kind in ('field', 'index'):
            chain.append(e)
            e = e.obj
        chain.reverse()                      # from the variable outward: the order they're evaluated in
        if not any(x.kind == 'index' and makes_call(x.idx) for x in chain):
            return st
        temps = []
        for x in chain:
            if x.kind == 'index' and makes_call(x.idx):
                code, owned = self.expr(x.idx, cx)
                t = self.tmp('_i')
                cx.pre.append(f"{self.ctype(x.idx.ty)} {t} = {code};")
                if owned and self.is_rc(x.idx.ty):
                    cx.post.append(f"rl_{mangle(x.idx.ty)}({t});")
                cx.fx.declare('$' + t, x.idx.ty, t, False)    # `$`: no Tern name can clash with it
                temps.append(t)
            else:
                temps.append(None)

        def rebuild(place):
            parts, e = [], place
            while e.kind in ('field', 'index'):
                parts.append(e)
                e = e.obj
            for x, t in zip(reversed(parts), temps):
                y = copy.copy(x)
                y.obj = e
                if t:
                    y.idx = N('name', x.idx.line, name='$' + t)
                    y.idx.ty = x.idx.ty
                e = y
            return e
        st = copy.copy(st)
        st.target = rebuild(st.target)
        st.expr = copy.copy(st.expr)
        st.expr.l = rebuild(st.expr.l)
        return st

    def str_appends(self, r, cx):
        """The statements for `\x01 += r` on a string. A slice or an f-string appends its
        pieces directly, without building the substring or the formatted string first."""
        if r.kind == 'slice' and r.ty == 'str':
            c = self.borrow(cx, *self.expr(r.obj, cx), 'str')
            lo = self.expr(r.lo, cx)[0] if r.lo is not None else 'INT64_C(0)'
            hi = self.expr(r.hi, cx)[0] if r.hi is not None else 'INT64_MAX'
            return [f"str_append_slice(&\x01, {c}, {lo}, {hi}, {self.ln(r.line)});"]
        if r.kind == 'fstr':
            out = []
            for kind, part in r.parts:
                if kind == 'lit':
                    lit, n = c_bytes(part)
                    out.append(f"str_append_raw(&\x01, {lit}, {n});")
                else:
                    c = self.borrow(cx, *self.expr(part, cx), part.ty)
                    fn = {'str': 'str_append', 'int': 'str_append_int', 'float': 'str_append_float',
                          'bool': 'str_append_bool'}[part.ty]
                    out.append(f"{fn}(&\x01, {c});")
            return out
        c = self.borrow(cx, *self.expr(r, cx), 'str')
        return [f"str_append(&\x01, {c});"]

    def emit(self, lines, ind, cx, body):
        pad = '    ' * ind
        if not cx.pre and not cx.post:
            for b in body:
                lines.append(pad + b)
            return
        lines.append(pad + '{')
        for p in cx.pre:
            lines.append(pad + '    ' + p)
        for b in body:
            lines.append(pad + '    ' + b)
        for p in cx.post:
            lines.append(pad + '    ' + p)
        lines.append(pad + '}')

    def stmt(self, st, fx, lines, ind):
        pad = '    ' * ind
        k = st.kind
        cx = StmtCtx(fx)
        if k == 'assign':
            st = self.index_once(st, cx)
        if k == 'decl':
            cname = self.uniq(st.name)
            code = self.own(cx, *self.expr(st.expr, cx), st.ty)
            lines.append(pad + f"{self.ctype(st.ty)} {cname};")
            self.emit(lines, ind, cx, [f"{cname} = {code};"])
            v = fx.declare(st.name, st.ty, cname, self.is_rc(st.ty))
            if st.expr.kind == 'lambda' and st.name not in self.cur_assigned:
                v.known_code = getattr(st.expr, 'code_name', None)
            if getattr(st, 'static_unique', False) and fx.parent is None:
                fx.unique.add(v)
                if getattr(st, 'fixed_len', False):
                    # length can never change: keep it in a register so LLVM can
                    # remove bounds checks and unroll loops over it
                    n = f"INT64_C({len(st.expr.items)})" if st.expr.kind == 'array' else f"{cname}->len"
                    lines.append(pad + f"const int64_t {cname}_len = {n};")
                    v.len_expr = f"{cname}_len"
        elif k == 'assign' and st.target.kind == 'index' and is_map(self.place_ty(st.target.obj, fx)):
            mt = self.place_ty(st.target.obj, fx)
            kt, vt = map_kv(mt)
            vc = self.own(cx, *self.expr(st.expr, cx), vt)
            kc = self.own(cx, *self.expr(st.target.idx, cx), kt)
            base = self.place_lv(st.target.obj, cx)
            if self.compressed(st.target.obj, fx):
                tv = self.tmp('_m')
                self.emit(lines, ind, cx, [f"{{ uint32_t* _s = &{base}; {self.ctype(mt)} {tv} = {self.dec('*_s', mt)}; "
                                           f"{mangle(mt)}_put(&{tv}, {kc}, {vc}); *_s = tern_enc({tv}); }}"])
            else:
                self.emit(lines, ind, cx, [f"{mangle(mt)}_put(&{base}, {kc}, {vc});"])
        elif k == 'assign' and st.target.kind == 'index' and self.place_ty(st.target.obj, fx) == '[bool]':
            code = self.expr(st.expr, cx)[0]
            arr, idx, ln = self.bool_elem_place(st.target, cx)
            self.emit(lines, ind, cx, [f"Ab_setn({arr}, {idx}, {ln}, {code}, {self.ln(st.line)});" if ln
                                       else f"Ab_set({arr}, {idx}, {code}, {self.ln(st.line)});"])
        elif (k == 'assign' and st.target.kind == 'name' and st.expr.kind == 'bin' and st.expr.op == '+'
              and st.expr.ty == 'str' and st.expr.l.kind == 'name' and st.expr.l.name == st.target.name
              and st.target.name not in self.names_in(st.expr.r)):
            # s += x on a string: append in place when s isn't shared (amortized O(1))
            body = self.str_appends(st.expr.r, cx)
            lv = fx.lookup(st.target.name).lv
            self.emit(lines, ind, cx, [b.replace('\x01', lv) for b in body])
        elif (k == 'assign' and st.target.kind in ('field', 'index') and st.expr.kind == 'bin' and st.expr.op == '+'
              and st.expr.ty == 'str' and self.same_place(st.expr.l, st.target)
              and not (self.names_in(st.target) & self.names_in(st.expr.r))):
            # s.f += x / xs[i] += x on a string: append in place too (the slot owns its string)
            body = self.str_appends(st.expr.r, cx)
            lv = self.place_lv(st.target, cx)
            if self.compressed(st.target, fx):
                self.emit(lines, ind, cx, [f"{{ uint32_t* _p = &{lv}; Str_t* _s = (Str_t*)tern_dec(*_p); "
                                           + " ".join(b.replace('\x01', '_s') for b in body) + " *_p = tern_enc(_s); }"])
            else:
                self.emit(lines, ind, cx, [b.replace('\x01', lv) for b in body])
        elif k == 'assign':
            tt = self.place_ty(st.target, fx)
            code = self.own(cx, *self.expr(st.expr, cx), tt)
            if self.is_rc(tt):
                tmp = self.tmp()
                cx.pre.append(f"{self.ctype(tt)} {tmp} = {code};")
                lv = self.place_lv(st.target, cx)
                if self.compressed(st.target, fx):
                    self.emit(lines, ind, cx, [f"{{ uint32_t* _p = &{lv}; {self.ctype(tt)} _o = {self.dec('*_p', tt)}; "
                                               f"*_p = tern_enc({tmp}); rl_{mangle(tt)}(_o); }}"])
                else:
                    self.emit(lines, ind, cx, [f"{{ {self.ctype(tt)}* _p = &{lv}; rl_{mangle(tt)}(*_p); *_p = {tmp}; }}"])
            else:
                lv = self.place_lv(st.target, cx)
                self.emit(lines, ind, cx, [f"{lv} = {code};"])
        elif k == 'fndecl':
            f = st.fn
            cname = self.uniq(f.name)
            code, _ = self.closure(st, [(p.name, p.mode, p.pty) for p in f.params], f.ret, f.body, fx, cx,
                                   self_name=f.name)
            lines.append(pad + f"tern_fnv* {cname};")
            self.emit(lines, ind, cx, [f"{cname} = {code};"])
            fx.declare(f.name, st.ty, cname, True).known_code = st.code_name
        elif k == 'exprstmt':
            code, owned = self.expr(st.expr, cx)
            body = []
            if owned and self.is_rc(st.expr.ty):
                body.append(f"rl_{mangle(st.expr.ty)}({code});")
            elif code != '((void)0)':
                body.append(f"(void)({code});")
            self.emit(lines, ind, cx, body)
        elif k == 'return':
            body = []
            if st.expr is not None:
                code = self.own(cx, *self.expr(st.expr, cx), st.expr.ty)
                cx.pre.append(f"{self.ctype(st.expr.ty)} _r = {code};")
            rel = []
            for sc in reversed(fx.scopes):
                self.release_scope(sc, rel, 0)
            cx.post.extend(rel)
            cx.post.append("return _r;" if st.expr is not None else "return;")
            self.emit(lines, ind, cx, body)
        elif k == 'if':
            c = self.expr(st.cond, cx)[0]
            then_l, else_l = [], []
            self.block(st.then, fx, then_l, ind + 1)
            self.block(st.els, fx, else_l, ind + 1)
            if cx.pre or cx.post:
                lines.append(pad + '{')
                lines.extend(pad + '    ' + p for p in cx.pre)
                lines.append(pad + f"    bool _c = {c};")
                lines.extend(pad + '    ' + p for p in cx.post)
                c = '_c'
            lines.append(pad + f"if ({c}) {{")
            lines.extend(then_l)
            if else_l:
                lines.append(pad + "} else {")
                lines.extend(else_l)
            lines.append(pad + '}')
            if cx.pre or cx.post:
                lines.append(pad + '}')
        elif k == 'while':
            added = self.hoist_unique(self.hoistable_arrays(st.body, [st.cond]), fx, lines, pad)
            c = self.expr(st.cond, cx)[0]
            body_l = []
            fx.loops.append(len(fx.scopes))
            self.block(st.body, fx, body_l, ind + 1)
            fx.loops.pop()
            fx.unique.difference_update(added)
            if cx.pre or cx.post:
                lines.append(pad + "for (;;) {")
                lines.extend(pad + '    ' + p for p in cx.pre)
                lines.append(pad + f"    bool _c = {c};")
                lines.extend(pad + '    ' + p for p in cx.post)
                lines.append(pad + "    if (!_c) break;")
            else:
                lines.append(pad + f"while ({c}) {{")
            lines.extend(body_l)
            lines.append(pad + '}')
        elif k == 'for':
            lo = self.expr(st.lo, cx)[0]
            hi = self.expr(st.hi, cx)[0]
            iv = self.uniq(st.var)
            hv = self.tmp('_hi')
            body_l = []
            added = self.hoist_unique(self.hoistable_arrays(st.body), fx, lines, pad)
            fx.loops.append(len(fx.scopes))
            self.block(st.body, fx, body_l, ind + 2, pre_decls=[(st.var, 'int', iv)])
            fx.loops.pop()
            fx.unique.difference_update(added)
            lines.append(pad + '{')
            lines.extend(pad + '    ' + p for p in cx.pre)
            lines.append(pad + f"    int64_t {iv}_lo = {lo}, {hv} = {hi};")
            lines.extend(pad + '    ' + p for p in cx.post)
            lines.append(pad + f"    for (int64_t {iv} = {iv}_lo; {iv} < {hv}; {iv}++) {{")
            lines.extend(body_l)
            lines.append(pad + '    }')
            lines.append(pad + '}')
        elif k == 'foreach' and st.iter.ty.startswith('chan['):
            self.foreach_chan(st, fx, cx, lines, ind)
        elif k == 'foreach':
            code, owned = self.expr(st.iter, cx)
            t = st.iter.ty
            it, nv, kv = self.tmp('_it'), self.tmp('_n'), self.tmp('_k')
            ln = self.fixed_len_of(st.iter, cx) if st.iter.kind == 'name' else None
            lines.append(pad + '{')
            lines.extend(pad + '    ' + p for p in cx.pre)
            lines.append(pad + f"    {self.ctype(t)} {it} = {code};")
            # an owned temporary being looped over lives in a scope around the loop, so
            # `return` inside the loop releases it (and `break` leaves it for after the loop)
            fx.scopes.append([VarC('', t, it, owned and self.is_rc(t))])
            xv = self.uniq(st.var)
            decls, body_l = [], []
            if is_map(t):
                # entries in insertion order; deleted ones have h == 0
                kt, vt = map_kv(t)
                lines.append(pad + f"    const uint32_t {nv} = {it}->used;")
                body_l.append(pad + f"        if (!{it}->e[{kv}].h) continue;")
                body_l.append(pad + f"        {self.ctype(kt)} {xv} = {self.dec(f'{it}->e[{kv}].key', kt)};")
                decls.append((st.var, kt, xv))
                if st.var2:
                    yv = self.uniq(st.var2)
                    body_l.append(pad + f"        {self.ctype(vt)} {yv} = {self.dec(f'{it}->e[{kv}].val', vt)};")
                    decls.append((st.var2, vt, yv))
            else:
                lines.append(pad + f"    const int64_t {nv} = {ln or it + '->len'};")
                et = 'str' if t == 'str' else elem(t)
                if t == 'str':
                    read = f"tern_chars[(unsigned char){it}->data[{kv}]]"
                elif t == '[bool]':
                    read = f"Ab_bit({it}, {kv})"
                else:
                    read = self.dec(f"{it}->data[{kv}]", et)
                if st.var2:                              # for i, x in xs
                    body_l.append(pad + f"        int64_t {xv} = {kv};")
                    decls.append((st.var, 'int', xv))
                    yv = self.uniq(st.var2)
                    body_l.append(pad + f"        {self.ctype(et)} {yv} = {read};")
                    decls.append((st.var2, et, yv))
                else:
                    body_l.append(pad + f"        {self.ctype(et)} {xv} = {read};")
                    decls.append((st.var, et, xv))
            fx.loops.append(len(fx.scopes))
            self.block(st.body, fx, body_l, ind + 2, pre_decls=decls)
            fx.loops.pop()
            lines.append(pad + f"    for (int64_t {kv} = 0; {kv} < {nv}; {kv}++) {{")
            lines.extend(body_l)
            lines.append(pad + '    }')
            self.release_scope(fx.scopes.pop(), lines, ind + 1)
            lines.extend(pad + '    ' + p for p in cx.post)
            lines.append(pad + '}')
        elif k == 'match':
            self.gen_match(st, fx, cx, lines, ind)
        elif k in ('break', 'continue'):
            rel = []
            for sc in reversed(fx.scopes[fx.loops[-1]:]):
                self.release_scope(sc, rel, 0)
            for r in rel:
                lines.append(pad + r)
            lines.append(pad + f"{k};")
        elif k == 'pass':
            pass
        elif k == 'scope':
            self.scope(st, fx, lines, ind)

    def gen_match(self, st, fx, cx, lines, ind):
        """match -> an if / else-if chain (so break/continue inside an arm reach the loop)."""
        pad = '    ' * ind
        code, owned = self.expr(st.subject, cx)
        t = st.subject.ty
        node = self.structs.get(t) if self.is_enum(t) else None
        m = self.tmp('_m')
        lines.append(pad + '{')
        lines.extend(pad + '    ' + p for p in cx.pre)
        lines.append(pad + f"    {self.ctype(t)} {m} = {code};")
        first = True
        for pat, body in st.arms:
            decls, body_l = [], []
            if pat[0] == 'any':
                cond = None
            elif pat[0] == 'lit':
                lit = self.expr(pat[1], cx)[0]
                cond = f"str_eq({m}, {lit})" if t == 'str' else f"{m} == {lit}"
            else:
                _, vname, _, binds, _ = pat
                idx = [v for v, _ in node.variants].index(vname)
                cond = f"{m}.tag == {idx}"
                for b, (f, ft) in zip(binds, dict(node.variants)[vname]):
                    if b == '_':
                        continue
                    stored = f"{m}.u.{cf(vname)}.{cf(f)}"
                    if (vname, f) in node.boxed:
                        val = self.dec(f"(({self.ctype('[' + ft + ']')})tern_dec({stored}))->data[0]", ft)
                    else:
                        val = self.dec(stored, ft)
                    cname = self.uniq(b)
                    body_l.append(pad + f"        {self.ctype(ft)} {cname} = {val};")   # borrowed from the subject
                    decls.append((b, ft, cname))
            self.block(body, fx, body_l, ind + 2, pre_decls=decls)
            head = ('if' if first else '} else if') + f" ({cond}) {{" if cond else ('if (1) {' if first else '} else {')
            lines.append(pad + '    ' + head)
            lines.extend(body_l)
            first = False
            if cond is None:
                break                                  # later arms can't be reached
        if not first:
            lines.append(pad + '    }')
        if owned and self.is_rc(t):
            lines.append(pad + f"    rl_{mangle(t)}({m});")
        lines.extend(pad + '    ' + p for p in cx.post)
        lines.append(pad + '}')

    def scope(self, st, fx, lines, ind):
        pad = '    ' * ind
        for v in getattr(st, 'hoisted', []):
            cname = self.uniq(v.name)
            lines.append(pad + f"{self.ctype(v.ty)} {cname} = {{0}};")
            fx.declare(v.name, v.ty, cname, self.is_rc(v.ty))
        sc = self.tmp('_sc')
        lines.append(pad + '{')
        lines.append(pad + f"    tern_scope {sc} = {{ 0, tern_catch != NULL, 0, NULL }}; TERN_SCOPE_ENTER();")
        # arrays written element-wise by `spawn for` are made unique once, up front,
        # so the parallel iterations never race on copy-on-write
        for t in st.tasks:
            for name in getattr(t, 'unique_names', []):
                v = fx.lookup(name)
                lines.append(pad + f"    {mangle(v.ty)}_unique(&{v.lv});")
        for n, t in enumerate(st.tasks):
            last = n == len(st.tasks) - 1
            tname = self.tmp('task')
            tx = FnCtx(self, parent=fx)
            body_l = []
            if t.kind == 'spawnfor':
                cx = StmtCtx(fx)
                lo = self.expr(t.lo, cx)[0]
                hi = self.expr(t.hi, cx)[0]
                iv = self.uniq(t.var)
                for name in t.unique_names:
                    tx.unique.add(tx.lookup(name))
                self.block(t.body, tx, body_l, 2, pre_decls=[(t.var, 'int', iv)])
                body = [f"    for (int64_t {iv} = _lo; {iv} < _hi; {iv}++) {{"] + body_l + ["    }"]
            else:
                self.block(t.body, tx, body_l, 1)
                body = ["    (void)_lo; (void)_hi;"] + body_l
            env = self.tmp('env')
            fields = ' '.join(f"{ct} {f};" for f, ct, _ in tx.captures) or 'char unused;'
            self.env_defs.append(f"struct {env} {{ {fields} }};")
            self.task_protos.append(f"static void {tname}(void* _env, int64_t _lo, int64_t _hi);")
            self.task_defs.append(
                f"static void {tname}(void* _env, int64_t _lo, int64_t _hi) {{\n"
                f"    struct {env}* E = (struct {env}*)_env; (void)E;\n" + '\n'.join(body) + "\n}\n")
            ev = self.tmp('_e')
            init = ', '.join(addr for _, _, addr in tx.captures) or '0'
            lines.append(pad + f"    struct {env} {ev} = {{ {init} }};")
            if t.kind == 'spawnfor':
                js = self.tmp('_js')
                lines.append(pad + '    {')
                lines.extend(pad + '        ' + p for p in cx.pre)
                lines.append(pad + f"        int64_t _lo = {lo}, _hi = {hi};")
                lines.extend(pad + '        ' + p for p in cx.post)
                lines.append(pad + f"        tern_job {js}[TERN_MAX_CHUNKS];")
                align = 64 if any(fx.lookup(nm).ty == '[bool]' for nm in t.unique_names) else 1
                lines.append(pad + f"        tern_spawn_for(&{sc}, {js}, {tname}, &{ev}, _lo, _hi, {'true' if last else 'false'}, {align});")
                lines.append(pad + '    }')
            elif last:
                lines.append(pad + f"    tern_call(&{sc}, {tname}, &{ev}, 0, 0);")
            else:
                j = self.tmp('_j')
                lines.append(pad + f"    tern_job {j};")
                lines.append(pad + f"    tern_spawn(&{sc}, &{j}, {tname}, &{ev}, 0, 0);")
        lines.append(pad + f"    tern_wait(&{sc}); TERN_SCOPE_EXIT();")
        lines.append(pad + '}')

    # ---- places
    def place_ty(self, e, fx):
        if e.kind == 'name':
            return fx.lookup(e.name).ty
        t = self.place_ty(e.obj, fx)
        if e.kind == 'field':
            return dict(self.structs[t].fields)[e.name]
        if is_map(t):
            return map_kv(t)[1]
        return elem(t)

    def place_lv(self, e, cx):
        """C lvalue for a place we're about to write (arrays made unique on the way)."""
        if e.kind == 'name':
            return cx.fx.lookup(e.name).lv
        base = self.place_lv(e.obj, cx)
        if e.kind == 'field':
            return f"({base}).{cf(e.name)}"
        t = self.place_ty(e.obj, cx.fx)
        if is_map(t):
            key = self.borrow(cx, *self.expr(e.idx, cx), e.idx.ty)
            uq = f"{mangle(t)}_unique_c" if self.compressed(e.obj, cx.fx) else f"{mangle(t)}_unique"
            return f"(*{mangle(t)}_slotw({uq}(&{base}), {key}, {self.ln(e.line)}))"
        idx = self.expr(e.idx, cx)[0]
        if e.obj.kind == 'name' and cx.fx.lookup(e.obj.name) in cx.fx.unique:
            ln = self.fixed_len_of(e.obj, cx)
            if ln:
                return f"(*{mangle(t)}_atn({base}, {idx}, {ln}, {self.ln(e.line)}))"
            return f"(*{mangle(t)}_at({base}, {idx}, {self.ln(e.line)}))"
        uq = f"{mangle(t)}_unique_c" if self.compressed(e.obj, cx.fx) else f"{mangle(t)}_unique"
        return f"(*{mangle(t)}_at({uq}(&{base}), {idx}, {self.ln(e.line)}))"

    def same_place(self, a, b):
        """a and b name the same field / element, through plain names and fields (an index
        must be a variable or a literal, so evaluating it twice changes nothing)."""
        if a.kind != b.kind:
            return False
        if a.kind == 'name':
            return a.name == b.name
        if a.kind == 'field':
            return a.name == b.name and self.same_place(a.obj, b.obj)
        if a.kind == 'index':
            same_idx = (a.idx.kind == b.idx.kind == 'name' and a.idx.name == b.idx.name) or \
                       (a.idx.kind == b.idx.kind == 'lit' and a.idx.v == b.idx.v)
            return same_idx and self.same_place(a.obj, b.obj)
        return False

    def names_in(self, node):
        out = set()

        def walk(x):
            if isinstance(x, N):
                if x.kind == 'name':
                    out.add(x.name)
                for v in x.__dict__.values():
                    walk(v)
            elif isinstance(x, (list, tuple)):
                for y in x:
                    walk(y)
        walk(node)
        return out

    def bool_elem_place(self, e, cx):
        """For a write to `flags[i]`: (unique array expr, index expr, fixed length or None)."""
        base = self.place_lv(e.obj, cx)
        idx = self.expr(e.idx, cx)[0]
        known = e.obj.kind == 'name' and cx.fx.lookup(e.obj.name) in cx.fx.unique
        uq = "Ab_unique_c" if self.compressed(e.obj, cx.fx) else "Ab_unique"
        arr = base if known else f"{uq}(&{base})"
        return arr, idx, self.fixed_len_of(e.obj, cx) if known else None

    def fixed_len_of(self, e, cx):
        if e.kind == 'name' and not getattr(e, 'fnval', None):
            return cx.fx.lookup(e.name).len_expr
        return None

    # ---- ownership helpers
    def own(self, cx, code, owned, ty):
        """Make an expression's value owned (+1) so it can be stored."""
        if owned or not self.is_rc(ty):
            return code
        tmp = self.tmp()
        cx.pre.append(f"{self.ctype(ty)} {tmp} = {code}; rt_{mangle(ty)}({tmp});")
        return tmp

    def borrow(self, cx, code, owned, ty):
        """Use a value without keeping it; owned temporaries are released after the statement."""
        if not owned or not self.is_rc(ty):
            return code
        tmp = self.tmp()
        cx.pre.append(f"{self.ctype(ty)} {tmp} = {code};")
        cx.post.append(f"rl_{mangle(ty)}({tmp});")
        return tmp

    # ---- expressions: return (C code, owned?)
    def expr(self, e, cx):
        k = e.kind
        if k == 'lit':
            if e.lk == 'int':
                return ("INT64_MIN" if e.v == -2 ** 63 else f"INT64_C({e.v})"), False
            if e.lk == 'float':
                return repr(float(e.v)), False
            if e.lk == 'bool':
                return ('true' if e.v else 'false'), False
            if e.lk == 'ptr':
                return '((void*)0)', False
            if e.v not in self.lits:
                self.lits[e.v] = f"tern_lit{len(self.lits)}"
            return self.lits[e.v], False     # immortal: no refcounting needed
        if k == 'name' and getattr(e, 'fnval', None):
            return self.fn_value(e.fnval), False          # immortal: no refcounting needed
        if k == 'name':
            return cx.fx.lookup(e.name).lv, False
        if k == 'lambda':
            return self.closure(e, [(p.name, p.mode, p.pty) for p in e.params], e.ret_ty,
                                self.lambda_body(e), cx.fx, cx)
        if k == 'callv':
            return self.call_value(e, cx)
        if k == 'field':
            c = self.borrow(cx, *self.expr(e.obj, cx), e.obj.ty)
            return self.dec(f"({c}).{cf(e.name)}", e.ty), False
        if k == 'index' and e.obj.ty == 'str':
            c = self.borrow(cx, *self.expr(e.obj, cx), 'str')
            return f"str_at({c}, {self.expr(e.idx, cx)[0]}, {self.ln(e.line)})", False
        if k == 'slice':
            c = self.borrow(cx, *self.expr(e.obj, cx), e.obj.ty)
            lo = self.expr(e.lo, cx)[0] if e.lo is not None else 'INT64_C(0)'
            hi = self.expr(e.hi, cx)[0] if e.hi is not None else 'INT64_MAX'
            fn = 'str_slice' if e.ty == 'str' else f"{mangle(e.ty)}_slice"
            return f"{fn}({c}, {lo}, {hi}, {self.ln(e.line)})", True
        if k == 'fstr':
            tmp = self.tmp()
            cx.pre.append(f"Str_t* {tmp} = TERN_EMPTY_STR;")
            for kind, part in e.parts:
                if kind == 'lit':
                    lit, n = c_bytes(part)
                    cx.pre.append(f"str_append_raw(&{tmp}, {lit}, {n});")
                else:
                    c = self.borrow(cx, *self.expr(part, cx), part.ty)
                    fn = {'str': 'str_append', 'int': 'str_append_int', 'float': 'str_append_float',
                          'bool': 'str_append_bool'}[part.ty]
                    cx.pre.append(f"{fn}(&{tmp}, {c});")
            return tmp, True
        if k == 'bin' and e.ty == 'str':
            a = self.borrow(cx, *self.expr(e.l, cx), 'str')
            if e.op == '*':
                return f"str_repeat({a}, {self.expr(e.r, cx)[0]})", True
            b = self.borrow(cx, *self.expr(e.r, cx), 'str')
            return f"str_concat({a}, {b})", True
        if k == 'index' and is_map(e.obj.ty):
            c = self.borrow(cx, *self.expr(e.obj, cx), e.obj.ty)
            key = self.borrow(cx, *self.expr(e.idx, cx), e.idx.ty)
            return self.dec(f"(*{mangle(e.obj.ty)}_at({c}, {key}, {self.ln(e.line)}))", e.ty), False
        if k == 'index':
            c = self.borrow(cx, *self.expr(e.obj, cx), e.obj.ty)
            i = self.expr(e.idx, cx)[0]
            ln = self.fixed_len_of(e.obj, cx)
            if e.obj.ty == '[bool]':
                return (f"Ab_getn({c}, {i}, {ln}, {self.ln(e.line)})" if ln else f"Ab_get({c}, {i}, {self.ln(e.line)})"), False
            if ln:
                return self.dec(f"(*{mangle(e.obj.ty)}_atn({c}, {i}, {ln}, {self.ln(e.line)}))", e.ty), False
            return self.dec(f"(*{mangle(e.obj.ty)}_at({c}, {i}, {self.ln(e.line)}))", e.ty), False
        if k == 'neg':
            c = self.expr(e.e, cx)[0]
            if e.ty == 'int':
                return f"((int64_t)(0 - (uint64_t)({c})))", False
            return f"(-({c}))", False
        if k == 'not':
            return f"(!({self.expr(e.e, cx)[0]}))", False
        if k == 'bnot':
            return f"(~({self.expr(e.e, cx)[0]}))", False
        if k == 'bin':
            return self.binop(e, cx), False
        if k == 'array':
            t = e.ty
            m = mangle(t)
            tmp = self.tmp()
            cx.pre.append(f"{self.ctype(t)} {tmp} = {m}_new({len(e.items)});")
            if t == '[bool]':
                if e.items:
                    cx.pre.append(f"{tmp}->len = {len(e.items)};")
                for n, it in enumerate(e.items):
                    cx.pre.append(f"Ab_put({tmp}, {n}, {self.expr(it, cx)[0]});")
                return tmp, True
            for n, it in enumerate(e.items):
                c = self.own(cx, *self.expr(it, cx), elem(t))
                cx.pre.append(f"{tmp}->data[{n}] = {self.enc(c, elem(t))};")
            if e.items:
                cx.pre.append(f"{tmp}->len = {len(e.items)};")
            return tmp, True
        if k == 'map':
            m = mangle(e.ty)
            kt, vt = map_kv(e.ty)
            tmp = self.tmp()
            cx.pre.append(f"{self.ctype(e.ty)} {tmp} = {m}_new({len(e.items)});")
            for key, val in e.items:
                kc = self.own(cx, *self.expr(key, cx), kt)
                vc = self.own(cx, *self.expr(val, cx), vt)
                cx.pre.append(f"{m}_put(&{tmp}, {kc}, {vc});")
            return tmp, True
        if k == 'ifexpr':
            return self.if_expr(e, cx)
        if k == 'fill':
            n = self.expr(e.n, cx)[0]
            v = self.borrow(cx, *self.expr(e.v, cx), e.v.ty)
            tmp = self.tmp()
            cx.pre.append(f"{self.ctype(e.ty)} {tmp} = {mangle(e.ty)}_fill({n}, {v});")
            return tmp, True
        if k == 'new':
            st = self.structs[e.struct]
            parts = []
            for f, ft in st.fields:
                c = self.own(cx, *self.expr(e.fields[f], cx), ft)
                parts.append(f".{cf(f)} = {self.enc(c, ft)}")
            return f"(({self.ctype(e.struct)}){{ {', '.join(parts)} }})", True
        if k == 'call':
            return self.call(e, cx)
        if k == 'variant':
            node = self.structs[e.enum]
            idx = [v for v, _ in node.variants].index(e.name)
            ct = self.ctype(e.enum)
            parts = []
            for (f, ft), x in zip(dict(node.variants)[e.name], e.values):
                c = self.own(cx, *self.expr(x, cx), ft)
                if (e.name, f) in node.boxed:       # recursive field: a one-element array
                    bt = '[' + ft + ']'
                    tmp = self.tmp()
                    cx.pre.append(f"{self.ctype(bt)} {tmp} = {mangle(bt)}_new(1); "
                                  f"{tmp}->data[0] = {self.enc(c, ft)}; {tmp}->len = 1;")
                    parts.append(f".{cf(f)} = tern_enc({tmp})")
                else:
                    parts.append(f".{cf(f)} = {self.enc(c, ft)}")
            if parts:
                return f"(({ct}){{ .tag = {idx}, .u.{cf(e.name)} = {{ {', '.join(parts)} }} }})", self.is_rc(e.enum)
            return f"(({ct}){{ .tag = {idx} }})", False
        raise CompileError(e.line, f"codegen: unexpected {k}")

    def if_expr(self, e, cx):
        """`a if c else b`: a C `?:` when neither side needs statements or owns a value;
        otherwise an `if` that fills a temporary (owned, for refcounted values)."""
        c = self.expr(e.cond, cx)[0]
        sides = []
        for x in (e.then, e.els):
            sub = StmtCtx(cx.fx)
            code, owned = self.expr(x, sub)
            sides.append((sub, code, owned))
        rc = self.is_rc(e.ty)
        if not rc and not any(sub.pre or sub.post for sub, _, _ in sides):
            return f"({c} ? {sides[0][1]} : {sides[1][1]})", False
        tmp = self.tmp()
        parts = []
        for sub, code, owned in sides:
            val = self.own(sub, code, owned, e.ty) if rc else code
            parts.append(' '.join(sub.pre + [f"{tmp} = {val};"] + sub.post))
        cx.pre.append(f"{self.ctype(e.ty)} {tmp}; if ({c}) {{ {parts[0]} }} else {{ {parts[1]} }}")
        return tmp, rc

    def binop(self, e, cx):
        op = e.op
        if op in ('and', 'or'):
            a = self.expr(e.l, cx)[0]
            sub = StmtCtx(cx.fx)
            b = self.expr(e.r, sub)[0]
            cop = '&&' if op == 'and' else '||'
            if not sub.pre and not sub.post:
                return f"({a} {cop} {b})"
            tmp = self.tmp()
            test = tmp if op == 'and' else f"!{tmp}"
            cx.pre.append(f"bool {tmp} = {a};")
            cx.pre.append(f"if ({test}) {{ " + ' '.join(sub.pre) + f" {tmp} = {b}; " + ' '.join(sub.post) + " }")
            return tmp
        if op == 'in':
            a = self.borrow(cx, *self.expr(e.l, cx), e.l.ty)
            b = self.borrow(cx, *self.expr(e.r, cx), e.r.ty)
            return f"str_contains({b}, {a})" if e.r.ty == 'str' else f"{mangle(e.r.ty)}_contains({b}, {a})"
        if self.is_enum(e.l.ty):                 # payload-free enums compare by variant
            a = self.expr(e.l, cx)[0]
            b = self.expr(e.r, cx)[0]
            return f"(({a}).tag {op} ({b}).tag)"
        if e.l.ty == 'str':
            a = self.borrow(cx, *self.expr(e.l, cx), 'str')
            b = self.borrow(cx, *self.expr(e.r, cx), 'str')
            if op == '==':
                return f"str_eq({a}, {b})"
            if op == '!=':
                return f"(!str_eq({a}, {b}))"
            return f"(str_cmp({a}, {b}) {op} 0)"
        a = self.expr(e.l, cx)[0]
        b = self.expr(e.r, cx)[0]
        if e.l.ty == 'int' and op in ('+', '-', '*'):
            return f"((int64_t)((uint64_t)({a}) {op} (uint64_t)({b})))"
        if op in ('<<', '>>', '>>>'):
            n = e.r.v if e.r.kind == 'lit' else None             # a count written as a number: 0 to 63 (checked)
            if n is None:
                fn = {'<<': 'tern_shl', '>>': 'tern_shr', '>>>': 'tern_ushr'}[op]
                return f"{fn}({a}, {b}, {self.ln(e.line)})"
            if op == '>>':
                return f"(({a}) >> {n})"
            return f"((int64_t)((uint64_t)({a}) {op[:2]} {n}))"
        if e.l.ty == 'int' and op == '/':
            return f"tern_div({a}, {b}, {self.ln(e.line)})"
        if op == '%':
            return f"tern_mod({a}, {b}, {self.ln(e.line)})"
        return f"(({a}) {op} ({b}))"

    def call(self, e, cx):
        f = e.fn
        if f in BUILTINS:
            return self.builtin(e, cx)
        fn = self.fns[f]
        args, writeback = self.lower_args([(p.mode, p.pty) for p in fn.params], e.args, cx)
        for a in e.args:
            pa = a.place if a.kind == 'ref' else a
            ln = self.fixed_len_of(pa, cx) if pa.kind == 'name' else None
            if ln:
                cx.pre.append(f"__builtin_assume(({cx.fx.lookup(pa.name).lv})->len == {ln});")
        suffix = ''
        if f in self.u_variant and all(
                a.place.kind == 'name' and cx.fx.lookup(a.place.name) in cx.fx.unique
                for p, a in zip(fn.params, e.args) if p.mode == 'inout' and self.noesc.get((f, p.name))):
            suffix = '_u'
            for p in self.len_params(fn):
                a = e.args[[q.name for q in fn.params].index(p.name)]
                args.append(self.fixed_len_of(a.place, cx) or f"(({cx.fx.lookup(a.place.name).lv})->len)")
        return self.emit_call(f"{cfn(f)}{suffix}({', '.join(args)})", fn.ret, writeback, cx)

    def emit_call(self, code, ret, writeback, cx):
        if ret == 'void':
            cx.pre.append(code + ';')
            cx.pre.extend(writeback)
            return '((void)0)', False
        tmp = self.tmp()
        cx.pre.append(f"{self.ctype(ret)} {tmp} = {code};")
        cx.pre.extend(writeback)
        return tmp, self.is_rc(ret)

    def lower_args(self, params, arg_nodes, cx):
        """C arguments for (mode, type) parameters: `mut` ones by address (compressed slots and
        [bool] elements through a temporary written back after the call), `take` ones owned,
        read-only ones borrowed."""
        args, writeback = [], []
        for (mode, pty), a in zip(params, arg_nodes):
            if mode == 'inout' and a.place.kind == 'index' and self.place_ty(a.place.obj, cx.fx) == '[bool]':
                arr, idx, _ = self.bool_elem_place(a.place, cx)
                b = self.tmp('_b')
                cx.pre.append(f"bool {b} = Ab_get({arr}, {idx}, {self.ln(a.line)});")
                args.append('&' + b)
                writeback.append(f"Ab_set({arr}, {idx}, {b}, {self.ln(a.line)});")
            elif mode == 'inout' and self.compressed(a.place, cx.fx):
                sv, cv = self.tmp('_s'), self.tmp('_c')
                cx.pre.append(f"uint32_t* {sv} = &{self.place_lv(a.place, cx)}; "
                              f"{self.ctype(pty)} {cv} = {self.dec('*' + sv, pty)};")
                args.append('&' + cv)
                writeback.append(f"*{sv} = tern_enc({cv});")
            elif mode == 'inout':
                args.append('&' + self.place_lv(a.place, cx))
            elif mode == 'sink':
                args.append(self.sink_arg(a, cx, pty))
            else:
                args.append(self.borrow(cx, *self.expr(a, cx), a.ty))
        return args, writeback

    def sink_arg(self, a, cx, ty):
        # only a variable that owns its value is moved; a borrowed one (loop variable,
        # read-only parameter, captured outer variable) is copied: one retain
        v = cx.fx.lookup(a.name) if a.kind == 'name' else None
        if v is not None and v.owned and self.is_rc(ty):
            tmp = self.tmp()
            zero = f"{v.lv} = NULL;" if is_heap(ty) else f"memset(&{v.lv}, 0, sizeof({v.lv}));"
            cx.pre.append(f"{self.ctype(ty)} {tmp} = {v.lv}; {zero}")
            return tmp
        return self.own(cx, *self.expr(a, cx), ty)

    def builtin(self, e, cx):
        f = e.fn
        if f in TASK_FNS:
            return self.task_builtin(e, cx)
        if f == 'print':
            parts = []
            for n, a in enumerate(e.args):
                c = self.borrow(cx, *self.expr(a, cx), a.ty)
                if n:
                    parts.append("putchar(' ');")
                parts.append(f"pr_{mangle(a.ty)}({c}, false);")
            cx.pre.append("flockfile(stdout); " + ' '.join(parts) + " putchar('\\n'); funlockfile(stdout);")
            return '((void)0)', False
        if f == 'len':
            ln = self.fixed_len_of(e.args[0], cx)
            if ln:
                return ln, False
            c = self.borrow(cx, *self.expr(e.args[0], cx), e.args[0].ty)
            return f"(({c})->len)", False
        if f == 'pop':
            t = e.args[0].ty
            p = self.place_lv(e.args[0].place, cx)
            tmp = self.tmp()
            if self.compressed(e.args[0].place, cx.fx):
                sv, cv = self.tmp('_s'), self.tmp('_c')
                cx.pre.append(f"uint32_t* {sv} = &{p}; {self.ctype(t)} {cv} = {self.dec('*' + sv, t)}; "
                              f"{self.ctype(elem(t))} {tmp} = {mangle(t)}_pop(&{cv}, {self.ln(e.line)}); *{sv} = tern_enc({cv});")
            else:
                cx.pre.append(f"{self.ctype(elem(t))} {tmp} = {mangle(t)}_pop(&{p}, {self.ln(e.line)});")
            return tmp, self.is_rc(elem(t))
        if f in ('map', 'filter', 'sort_by'):
            return self.hof(e, cx)
        if f == 'is_null':
            return f"({self.expr(e.args[0], cx)[0]} == NULL)", False
        if f == 'chr':
            return f"tern_chr({self.expr(e.args[0], cx)[0]}, {self.ln(e.line)})", False
        if f == 'push':
            t = e.args[0].ty
            p = self.place_lv(e.args[0].place, cx)
            v = self.sink_arg(e.args[1], cx, elem(t))
            if self.compressed(e.args[0].place, cx.fx):
                sv, cv = self.tmp('_s'), self.tmp('_c')
                cx.pre.append(f"{{ uint32_t* {sv} = &{p}; {self.ctype(t)} {cv} = {self.dec('*' + sv, t)}; "
                              f"{mangle(t)}_push(&{cv}, {v}); *{sv} = tern_enc({cv}); }}")
            else:
                cx.pre.append(f"{mangle(t)}_push(&{p}, {v});")
            return '((void)0)', False
        if f in ('min', 'max'):
            a = self.expr(e.args[0], cx)[0]
            b = self.expr(e.args[1], cx)[0]
            op = '<' if f == 'min' else '>'
            ta, tb = self.tmp(), self.tmp()
            ct = self.ctype(e.ty)
            cx.pre.append(f"{ct} {ta} = {a}; {ct} {tb} = {b};")
            return f"({ta} {op} {tb} ? {ta} : {tb})", False
        if f == 'copy':
            code, owned = self.expr(e.args[0], cx)
            return self.own(cx, code, owned, e.ty), self.is_rc(e.ty)
        if f == 'http.serve':
            return self.gen_serve(e, cx)
        if f in STD_FNS:
            want, ret, tmpl = STD_FNS[f]
            self.std_mods.add(f.split('.')[0])
            if f.startswith('db.'):
                self.uses_sqlite = True
            if f == 'db.query':
                self.uses_db_query = True
            if f.startswith('net.') or f.startswith('tls.'):
                self.uses_async = True
            a = [self.borrow(cx, *self.expr(x, cx), x.ty) for x in e.args]
            call = tmpl.format(*a, line=self.ln(e.line))
            if ret == 'void':
                cx.pre.append(call + ';')
                return '((void)0)', False
            if not f.startswith('math.'):
                # files, the clock, random numbers, the database: run it now, in order with the calls around it
                tmp = self.tmp()
                cx.pre.append(f"{self.ctype(ret)} {tmp} = {call};")
                return tmp, self.is_rc(ret)
            return call, self.is_rc(ret)
        if f == 'json.encode':
            t = e.args[0].ty
            self.need_json(t, self.json_enc)
            c = self.borrow(cx, *self.expr(e.args[0], cx), t)
            tmp = self.tmp()
            cx.pre.append(f"Str_t* {tmp} = TERN_EMPTY_STR; je_{mangle(t)}(&{tmp}, {c});")
            return tmp, True
        if f == 'db.query_into':
            self.uses_sqlite = True
            a = [self.borrow(cx, *self.expr(x, cx), x.ty) for x in e.args[:3]]
            place = e.args[3].place
            t = self.place_ty(place, cx.fx)
            self.db_rows.add(t)
            lv = self.place_lv(place, cx)
            n = self.tmp('_n')
            if self.compressed(place, cx.fx):
                slot, cur = self.tmp('_s'), self.tmp('_c')
                cx.pre.append(f"uint32_t* {slot} = &{lv}; {self.ctype(t)} {cur} = {self.dec('*' + slot, t)};")
                cx.pre.append(f"int64_t {n} = tern_dbq_{mangle(t)}(({a[0]}).handle, {a[1]}, (StrArr_t*){a[2]}, &{cur}); "
                              f"*{slot} = tern_enc({cur});")
            else:
                cx.pre.append(f"int64_t {n} = tern_dbq_{mangle(t)}(({a[0]}).handle, {a[1]}, (StrArr_t*){a[2]}, &{lv});")
            return n, False
        if f == 'json.decode':
            text = self.borrow(cx, *self.expr(e.args[0], cx), 'str')
            place = e.args[1].place
            t = self.place_ty(place, cx.fx)
            self.need_json(t, self.json_dec)
            ct, m = self.ctype(t), mangle(t)
            lv = self.place_lv(place, cx)
            d, j, ok = self.tmp('_d'), self.tmp('_j'), self.tmp('_ok')
            if self.compressed(place, cx.fx):
                slot = self.tmp('_s')
                cx.pre.append(f"uint32_t* {slot} = &{lv};")
                cur, store = self.dec(f"*{slot}", t), lambda v: f"*{slot} = tern_enc({v});"
            else:
                slot = self.tmp('_p')
                cx.pre.append(f"{ct}* {slot} = &{lv};")
                cur, store = f"*{slot}", lambda v: f"*{slot} = {v};"
            rc = self.is_rc(t)
            # decode into a copy, so bad input leaves the value untouched
            cx.pre.append(f"{ct} {d} = {cur}; {f'rt_{m}({d});' if rc else ''}")
            cx.pre.append(f"tern_jp {j} = {{ {text}->data, {text}->data + {text}->len, 0 }};")
            cx.pre.append(f"bool {ok} = jd_{m}(&{j}, &{d}) && (jp_ws(&{j}), {j}.p == {j}.end);")
            if rc:
                cx.pre.append(f"if ({ok}) {{ rl_{m}({cur}); {store(d)} }} else rl_{m}({d});")
            else:
                cx.pre.append(f"if ({ok}) {{ {store(d)} }}")
            return ok, False
        if f in ('get', 'keys', 'values'):
            a = [self.borrow(cx, *self.expr(x, cx), x.ty) for x in e.args]
            m = mangle(e.args[0].ty)
            if f == 'get':
                return f"{m}_get({a[0]}, {a[1]}, {a[2]})", False
            return f"{m}_{f}({a[0]})", True
        if f == 'remove':
            mt = e.args[0].ty
            key = self.borrow(cx, *self.expr(e.args[1], cx), e.args[1].ty)
            p = self.place_lv(e.args[0].place, cx)
            if self.compressed(e.args[0].place, cx.fx):
                tv = self.tmp('_m')
                cx.pre.append(f"{{ uint32_t* _s = &{p}; {self.ctype(mt)} {tv} = {self.dec('*_s', mt)}; "
                              f"{mangle(mt)}_remove(&{tv}, {key}); *_s = tern_enc({tv}); }}")
            else:
                cx.pre.append(f"{mangle(mt)}_remove(&{p}, {key});")
            return '((void)0)', False
        if f == 'str':
            t = e.args[0].ty
            code, owned = self.expr(e.args[0], cx)
            if t == 'str':
                return self.own(cx, code, owned, 'str'), True
            return f"str_of_{ {'int': 'int', 'float': 'float', 'bool': 'bool'}[t] }({code})", True
        if f in STR_FNS:
            a = [self.borrow(cx, *self.expr(x, cx), x.ty) for x in e.args]
            call = {
                'find': lambda: f"str_find({a[0]}, {a[1]})", 'contains': lambda: f"str_contains({a[0]}, {a[1]})",
                'starts_with': lambda: f"str_starts_with({a[0]}, {a[1]})",
                'ends_with': lambda: f"str_ends_with({a[0]}, {a[1]})",
                'replace': lambda: f"str_replace({a[0]}, {a[1]}, {a[2]})", 'trim': lambda: f"str_trim({a[0]})",
                'upper': lambda: f"str_case({a[0]}, true)", 'lower': lambda: f"str_case({a[0]}, false)",
                'to_int': lambda: f"str_to_int({a[0]}, {a[1]})", 'to_float': lambda: f"str_to_float({a[0]}, {a[1]})",
                'byte': lambda: f"str_byte({a[0]}, {a[1]}, {self.ln(e.line)})", 'repeat': lambda: f"str_repeat({a[0]}, {a[1]})",
                'split': lambda: f"((As_t*)str_split({a[0]}, {a[1]}))",
                'join': lambda: f"str_join({a[0]}, (StrArr_t*){a[1]})",
                'url_decode': lambda: f"str_url_decode({a[0]})", 'json_quote': lambda: f"str_json_quote({a[0]})",
            }[f]()
            return call, is_heap(e.ty)
        c = self.expr(e.args[0], cx)[0]
        if f == 'float':
            return f"((double)({c}))", False
        if f == 'int':
            return (f"tern_f2i({c}, {self.ln(e.line)})" if e.args[0].ty == 'float' else f"((int64_t)({c}))"), False
        if f == 'sqrt':
            return f"sqrt({c})", False
        if f == 'abs':
            return (f"fabs({c})" if e.ty == 'float' else f"({c} < 0 ? (int64_t)(0 - (uint64_t)({c})) : {c})"), False
        raise CompileError(e.line, f"codegen: unknown builtin {f}")

    def bodies(self):
        """Functions written in Tern (extern ones are C functions with a generated wrapper)."""
        return [f for f in self.fns.values() if f.body is not None]

    def program(self):
        self.srcfiles = self.src_files()
        self.file_ix = {f: i for i, f in enumerate(self.srcfiles)}
        self.analyze_uniqueness()
        for f in self.bodies():
            self.static_unique_locals(f)
        fn_code = [self.gen_fn(f) for f in self.bodies()]
        fn_code += [self.gen_fn(f, u=True) for f in self.bodies() if f.name in self.u_variant]
        self.std_mods |= {n.split('.')[0] for n in list(self.fns) + list(self.structs) if '.' in n}
        wrappers = [self.extern_wrapper(f) for f in self.externs()]
        rt = inline_runtime(os.path.join(HERE, 'runtime', 'tern_rt.h'))
        if self.handle_types:
            self.uses_async = True
        self.uses_web = 'web.Request' in self.structs      # import web: runtime/web.h + glue (webgen.py)
        if self.uses_web:
            self.uses_async = True
            self.task_defs.append(self.web_glue())
        return '\n'.join([
            "// generated by ternc", "#define TERN_WITH_STATS 1" if os.environ.get('TERN_STATS') else "",
            "#define TERN_WITH_SQLITE 1" if self.uses_sqlite else "",
            "#define TERN_WITH_HTTP 1" if self.uses_http else "",
            "#define TERN_WITH_ASYNC 1" if self.uses_async else "",
            "#define TERN_WITH_WEB 1" if self.uses_web else "",
            *[f"#define TERN_STD_{m.upper()} 1" for m in sorted(self.std_mods) if m.isidentifier()],
            *[f"#define {m} 1" for m in self.modes], rt,
            "// ---- C libraries (extern)", *self.extern_decls(),
            "// ---- task handles", *self.handle_decls(),
            "// ---- types", self.gen_types(),
            "// ---- task value types", *self.ty_desc_defs(), *self.run_thunks.values(),
            "// ---- string literals (immortal, created at startup)",
            *[f"static Str_t* {name};" for name in self.lits.values()],
            "// ---- prototypes", *[self.fn_sig(f) + ';' for f in self.fns.values()],
            "// ---- C function wrappers (and trampolines for Tern callbacks)",
            *self.__dict__.get('_tramps', {}).values(), *wrappers,
            "// ---- closures", *self.closure_protos,
            *[self.fn_sig(f, True) + ';' for f in self.fns.values() if f.name in self.u_variant],
            *self.env_defs, *self.task_protos,
            "// ---- JSON", *self.gen_json(),
            self.db_query_glue() if self.uses_db_query else "",
            *[self.db_rows_glue(t) for t in sorted(self.db_rows)],
            "// ---- functions", *fn_code, *self.task_defs, *self.closure_defs,
            "static void tern_init_lits(void) {",
            *[f"    {name} = str_literal({c_bytes(text)[0]}, {c_bytes(text)[1]});" for text, name in self.lits.items()],
            *[f"    {glob} = tern_fn_literal((void*){cfn(name)}__fv);" for name, glob in self.fn_values.items()],
            "}",
            *(self.lib_entry_points() if self.lib else self.main_entry_points()),
        ])

    def debug_tables(self):
        """The source files and Tern functions, for runtime errors' file names and call stacks."""
        main_dir = os.path.dirname(os.path.abspath(self.srcfiles[0])) if self.srcfiles else ''
        names = ', '.join(c_bytes(self.src_name(f, main_dir))[0] for f in self.srcfiles) or '""'
        fns = [(cfn(f.name), f.name) for f in self.bodies()]
        fns += [(cfn(f.name) + '_u', f.name) for f in self.bodies() if f.name in self.u_variant]
        fns += [(code, f"<fn in {name}>") for code, name in self.closure_names]
        fns.append(('tern_main_thread', 'main'))
        tab = ', '.join(f"{{(void*){c}, {c_bytes(n)[0]}}}" for c, n in fns)
        return ["static void* tern_main_thread(void* arg);",
                f"static const char *const tern_srcfiles_[] = {{{names}}};",
                f"static const tern_fninfo tern_fntab_[] = {{{tab}}};"], \
            (f"tern_srcfiles = tern_srcfiles_; tern_nsrcfiles = {max(1, len(self.srcfiles))}; "
             f"tern_fntab = tern_fntab_; tern_nfntab = {len(fns)}; ")

    def main_entry_points(self):
        tables, init = self.debug_tables()
        run = "tern_async_main(tn_main)" if self.uses_async else "tn_main()"    # with tasks, main() runs as one
        return tables + [
            f"static void* tern_main_thread(void* arg) {{ (void)arg; tern_init_chars(); tern_init_lits(); {run}; return NULL; }}",
            f"int main(int argc, char** argv) {{ tern_argc = argc; tern_argv = argv; {init}tern_init(); tern_run_main(tern_main_thread); tern_finish(); return 0; }}"]
