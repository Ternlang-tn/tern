# Part of ternc, the Tern compiler. See compiler/__init__.py for the layout.
from ..types import *  # noqa: F401,F403
from .names import *  # noqa: F401,F403

HANDLE_C = {'chan': 'tern_chan*', 'task': 'tern_task*', 'shared': 'tern_shared*'}


class AsyncMixin:
    """Tasks, channels, and shared cells (runtime/async.h). The runtime moves values of
    any type through a `tern_ty` descriptor (size, retain, release) generated per type."""

    def handle_ctype(self, t):
        return HANDLE_C[handle_parts(t)[0]]

    def handle_decls(self):
        """rc helpers and printers for handle types (before the struct helpers use them)."""
        out = []
        for t in sorted(self.handle_types):
            m, ct, kind = mangle(t), self.handle_ctype(t), handle_parts(t)[0]
            out.append(f"static inline void rt_{m}({ct} v) {{ rt_h(v); }} "
                       f"static inline void rl_{m}({ct} v) {{ rl_h(v); }} "
                       f"static void pr_{m}({ct} v, bool nested) {{ (void)v; (void)nested; fputs(\"<{kind}>\", stdout); }}")
        return out

    def ty_desc(self, t):
        """The tern_ty for values of type t (emitted once per type)."""
        if t == 'void':
            return 'NULL'
        m = mangle(t)
        self.ty_descs.add(t)
        return f"&tty_{m}"

    def ty_desc_defs(self):
        out = []
        for t in sorted(self.ty_descs):
            m, ct = mangle(t), self.ctype(t)
            if self.is_rc(t):
                out.append(f"static void tty_rt_{m}(void* p) {{ rt_{m}(*({ct}*)p); }} "
                           f"static void tty_rl_{m}(void* p) {{ rl_{m}(*({ct}*)p); }}")
                out.append(f"static const tern_ty tty_{m} = {{ sizeof({ct}), tty_rt_{m}, tty_rl_{m} }};")
            else:
                out.append(f"static const tern_ty tty_{m} = {{ sizeof({ct}), NULL, NULL }};")
        return out

    def spawn_thunk(self, ft):
        """Runs a task's closure and stores its result where the task keeps it."""
        m = mangle(ft)
        name = f"tern_run_{m}"
        if name not in self.run_thunks:
            ret = fn_parts(ft)[2]
            call = f"(({m}_code)f->code)(f)"
            body = f"{call};" if ret == 'void' else f"*({self.ctype(ret)}*)out = {call};"
            self.run_thunks[name] = f"static void {name}(tern_fnv* f, void* out) {{ (void)out; {body} }}"
        return name

    def task_builtin(self, e, cx):
        f, line = e.fn, self.ln(e.line)
        self.uses_async = True
        a = e.args

        def val(i):
            return self.borrow(cx, *self.expr(a[i], cx), a[i].ty)

        def inner():
            return handle_parts(a[0].ty)[1]

        def owned_tmp(i, t):
            v = self.tmp('_v')
            code = self.own(cx, *self.expr(a[i], cx), t)
            cx.pre.append(f"{self.ctype(t)} {v} = {code};")
            return v

        if f == 'task.spawn':
            ft = a[0].ty
            fv = self.own(cx, *self.expr(a[0], cx), ft)
            ret = fn_parts(ft)[2]
            return f"tern_spawn_task({fv}, {self.spawn_thunk(ft)}, {self.ty_desc(ret)})", True
        if f == 'task.select':
            t = handle_parts(elem(a[0].ty))[1]
            arr = val(0)
            args, writeback = self.lower_args([('inout', t)], [a[1]], cx)
            chs, r, i, v = self.tmp('_cs'), self.tmp('_r'), self.tmp('_i'), self.tmp('_v')
            ms = self.expr(a[2], cx)[0]
            release = f"rl_{mangle(t)}(*{args[0]}); " if self.is_rc(t) else ''
            cx.pre.append(f"tern_chan* {chs}[{arr}->len ? {arr}->len : 1]; "
                          f"for (uint32_t {i} = 0; {i} < {arr}->len; {i}++) {chs}[{i}] = (tern_chan*)tern_dec({arr}->data[{i}]); "
                          f"{self.ctype(t)} {v}; int64_t {r} = tern_chan_select({chs}, {arr}->len, &{v}, "
                          f"({ms}) < 0 ? -1 : ({ms}) * INT64_C(1000000), {line}); "
                          f"if ({r} >= 0) {{ {release}*{args[0]} = {v}; }}")
            cx.pre.extend(writeback)
            return r, False
        if f == 'task.blocking':
            ft = a[0].ty
            fv = val(0)
            ret = fn_parts(ft)[2]
            if ret == 'void':
                cx.pre.append(f"tern_blocking({fv}, {self.spawn_thunk(ft)}, NULL, 0, {line});")
                return '((void)0)', False
            r = self.tmp('_r')
            cx.pre.append(f"{self.ctype(ret)} {r}; tern_blocking({fv}, {self.spawn_thunk(ft)}, &{r}, sizeof {r}, {line});")
            return r, self.is_rc(ret)
        if f == 'task.channel':
            t = handle_parts(e.ty)[1]
            return f"tern_chan_new({val(0)}, {self.ty_desc(t)}, {line})", True
        if f == 'task.shared':
            v = owned_tmp(0, a[0].ty)
            return f"tern_shared_new(&{v}, {self.ty_desc(a[0].ty)})", True
        if f == 'task.yield_now':
            cx.pre.append("tern_yield();")
            return '((void)0)', False
        if f == 'task.sleep':
            cx.pre.append(f"tern_async_sleep({val(0)});")
            return '((void)0)', False
        h = val(0)
        if f == 'task.send':
            v = owned_tmp(1, inner())
            cx.pre.append(f"tern_chan_send({h}, &{v}, {line});")
            return '((void)0)', False
        if f in ('task.recv', 'task.join', 'task.get'):
            t = inner()
            if t == 'void':
                cx.pre.append(f"tern_join({h}, NULL, {line});")
                return '((void)0)', False
            r = self.tmp('_r')
            fn = {'task.recv': 'tern_chan_recv', 'task.join': 'tern_join', 'task.get': 'tern_shared_get'}[f]
            cx.pre.append(f"{self.ctype(t)} {r}; {fn}({h}, &{r}, {line});")
            return r, self.is_rc(t)
        if f in ('task.next', 'task.try_recv', 'task.recv_timeout'):
            t = inner()
            args, writeback = self.lower_args([('inout', t)], [a[1]], cx)
            r, ok = self.tmp('_r'), self.tmp('_ok')
            timeout = {'task.next': '-1', 'task.try_recv': '0'}.get(f) or f"({self.expr(a[2], cx)[0]}) * INT64_C(1000000)"
            release = f"rl_{mangle(t)}(*{args[0]}); " if self.is_rc(t) else ''
            cx.pre.append(f"{self.ctype(t)} {r}; bool {ok} = tern_chan_recv_ex({h}, &{r}, {timeout}, {line}) == 1; "
                          f"if ({ok}) {{ {release}*{args[0]} = {r}; }}")
            cx.pre.extend(writeback)
            return ok, False
        if f == 'task.close':
            cx.pre.append(f"tern_chan_close({h}, {line});")
            return '((void)0)', False
        if f == 'task.done':
            return f"tern_task_done({h}, {line})", False
        if f == 'task.cancel':
            cx.pre.append(f"tern_task_cancel({h}, {line});")
            return '((void)0)', False
        if f == 'task.set':
            v = owned_tmp(1, inner())
            cx.pre.append(f"tern_shared_set({h}, &{v}, {line});")
            return '((void)0)', False
        if f == 'task.update':
            t, ft = inner(), a[1].ty
            fv = val(1)
            ret = fn_parts(ft)[2]
            p, jb, sv = self.tmp('_p'), self.tmp('_jb'), self.tmp('_sv')
            call = f"(({mangle(ft)}_code)tern_fn_code({fv}, {line}))({fv}, {p})"
            # a runtime error inside f unlocks the cell on its way out
            cx.pre.append(f"{self.ctype(t)}* {p} = ({self.ctype(t)}*)tern_shared_lock({h}, {line}); "
                          f"tern_jmp_buf {jb}, *{sv} = tern_catch; tern_catch = &{jb}; "
                          f"if (tern_setjmp({jb})) {{ tern_catch = {sv}; tern_shared_unlock({h}); tern_fail(); }}")
            if ret == 'void':
                cx.pre.append(f"{call}; tern_catch = {sv}; tern_shared_unlock({h});")
                return '((void)0)', False
            r = self.tmp('_r')
            cx.pre.append(f"{self.ctype(ret)} {r} = {call}; tern_catch = {sv}; tern_shared_unlock({h});")
            return r, self.is_rc(ret)
        raise NotImplementedError(f)

    def foreach_chan(self, st, fx, cx, lines, ind):
        """for x in ch: receive until the channel is closed (and empty)."""
        pad = '    ' * ind
        self.uses_async = True
        code, owned = self.expr(st.iter, cx)
        t = st.iter.ty
        et = handle_parts(t)[1]
        it = self.tmp('_it')
        lines.append(pad + '{')
        lines.extend(pad + '    ' + p for p in cx.pre)
        lines.append(pad + f"    tern_chan* {it} = {code};")
        fx.scopes.append([VarC('', t, it, owned)])
        xv = self.uniq(st.var)
        body_l = []
        fx.loops.append(len(fx.scopes))
        self.block(st.body, fx, body_l, ind + 2, pre_decls=[(st.var, et, xv, self.is_rc(et))])
        fx.loops.pop()
        lines.append(pad + "    for (;;) {")
        lines.append(pad + f"        {self.ctype(et)} {xv};")
        lines.append(pad + f"        if (!tern_chan_next({it}, &{xv}, {self.ln(st.line)})) break;")
        lines.extend(body_l)
        lines.append(pad + '    }')
        self.release_scope(fx.scopes.pop(), lines, ind + 1)
        lines.extend(pad + '    ' + p for p in cx.post)
        lines.append(pad + '}')
