# Part of ternc, the Tern compiler. See compiler/__init__.py for the layout.
from ..ast import N
from ..types import *  # noqa: F401,F403
from .names import *  # noqa: F401,F403

# builtins that can end in a runtime error (others can't, short of running out of memory
# or passing 4 billion elements, which end the process in any case)
PANICKY_BUILTINS = {'pop', 'byte', 'random.int', 'http.serve', 'db.open', 'db.exec', 'db.query', 'db.query_into'}


class FfiMixin:
    """Calling C: `extern` functions. Each one gets a static wrapper `tn_<name>` with the
    usual Tern calling convention (so call sites, modes, and uniqueness work unchanged);
    the wrapper converts values to their C form and calls the real function."""

    def externs(self):
        return [f for f in self.fns.values() if f.body is None]

    def cstructs(self):
        return [st for st in self.structs.values() if getattr(st, 'cstruct', None) is not None]

    def is_cstruct(self, t):
        st = self.structs.get(t)
        return st is not None and getattr(st, 'cstruct', None) is not None

    def extern_blocks(self):
        seen, out = set(), []
        for f in self.externs() + self.cstructs():
            if id(f.extern) not in seen:
                seen.add(id(f.extern))
                out.append(f.extern)
        return out

    def c_build_inputs(self):
        """(C sources to compile alongside, -I dirs, linker flags) needed by extern blocks."""
        sources, incs, links = [], [], []
        for ext in self.extern_blocks():
            for s in ext.sources:
                if s not in sources:
                    sources.append(s)
            if ext.include_dir not in incs:
                incs.append(ext.include_dir)
            for lib in ext.links:
                flags = lib.split() if lib.startswith('-') else ['-l' + lib]
                for fl in flags:
                    if fl not in links or fl.startswith('-') and not fl.startswith('-l'):
                        links.append(fl)
        return sources, incs, links

    def extern_decls(self):
        out = ["#define TERN_STR_(x) #x", "#define TERN_STR(x) TERN_STR_(x)",
               "#define TERN_SYM(n) TERN_STR(__USER_LABEL_PREFIX__) n"]
        headers = []
        for ext in self.extern_blocks():
            if ext.header and ext.header not in headers:
                headers.append(ext.header)
        for h in headers:
            out.append(f'#include <{h[1:-1]}>' if h.startswith('<') else f'#include "{h}"')
        for st in self.cstructs():
            if st.extern.header is None:
                # no header: the C struct is laid out from the Tern fields (int64_t, double, ...)
                fields = ' '.join(f"{self.cstruct_ctype(ft)} {fn};" for fn, ft in st.fields)
                out.append(f"typedef struct {{ {fields} }} {st.cstruct};")
        for f in self.externs():
            if f.extern.header is None:
                # no header: declare it under a private name bound to the C symbol, so it
                # can't clash with a declaration some other header already made
                params = ', '.join(self.c_decl_param(p) for p in f.params) or 'void'
                cret = self.structs[f.ret].cstruct if self.is_cstruct(f.ret) else c_return_type(f.ret)
                out.append(f'extern {cret} tx_{cfn(f.name)[3:]}({params}) '
                           f'__asm__(TERN_SYM("{f.cname}"));')
        return out

    def cstruct_ctype(self, t):
        return self.structs[t].cstruct if self.is_cstruct(t) else C_SCALARS[t]

    def to_c(self, code, t):
        """C struct value from a Tern struct value (field by field: C converts each one)."""
        st = self.structs[t]
        parts = [f".{fn} = {self.to_c(f'({code}).{cf(fn)}', ft) if self.is_cstruct(ft) else f'({code}).{cf(fn)}'}"
                 for fn, ft in st.fields]
        return f"(({st.cstruct}){{ {', '.join(parts)} }})"

    def from_c(self, code, t):
        """Tern struct value from a C struct value."""
        st = self.structs[t]
        parts = [f".{cf(fn)} = {self.from_c(f'({code}).{fn}', ft) if self.is_cstruct(ft) else f'({C_SCALARS[ft]})({code}).{fn}'}"
                 for fn, ft in st.fields]
        return f"(({self.ctype(t)}){{ {', '.join(parts)} }})"

    def c_decl_param(self, p):
        if self.is_cstruct(p.pty):
            return self.structs[p.pty].cstruct + ('*' if p.mode == 'inout' else '')
        if c_callback_ok(p.pty):
            _, types, ret = fn_parts(p.pty)
            cb = f"{c_return_type(ret)} (*{p.name})({', '.join(['void*'] + [C_SCALARS[x] for x in types])})"
            return cb + f", void* {p.name}_ud"
        return c_param_type(p.pty, p.mode)

    def trampoline(self, t):
        """C calls a Tern function value through this: the value is the user-data pointer.
        (With the fast runtime the call must come on the thread that passed the callback,
        during the call it was passed to; portable builds allow any thread.)"""
        name = f"tern_tramp_{mangle(t)}"
        if name not in self.__dict__.setdefault('_tramps', {}):
            _, types, ret = fn_parts(t)
            params = ', '.join(['void* ud'] + [f"{C_SCALARS[x]} a{i}" for i, x in enumerate(types)])
            call = f"(({mangle(t)}_code)((tern_fnv*)ud)->code)((tern_fnv*)ud{''.join(f', a{i}' for i in range(len(types)))})"
            self._tramps[name] = (f"static {c_return_type(ret)} {name}({params}) {{ "
                                  f"{'' if ret == 'void' else 'return '}{call}; }}")
        return name

    def extern_wrapper(self, f):
        callee = f.cname if f.extern.header else f"tx_{cfn(f.name)[3:]}"
        pre, args, post = [], [], []
        for p in f.params:
            v = f"{p.name}_p"
            if self.is_cstruct(p.pty) and p.mode == 'inout':
                c = f"{p.name}_c"                  # copy in, let C change it, copy back
                pre.append(f"{self.structs[p.pty].cstruct} {c} = {self.to_c('*' + v, p.pty)};")
                post.append(f"*{v} = {self.from_c(c, p.pty)};")
                args.append('&' + c)
            elif self.is_cstruct(p.pty):
                args.append(self.to_c(v, p.pty))
            elif c_callback_ok(p.pty):
                args += [self.trampoline(p.pty), f"(void*){v}"]
            elif p.mode == 'inout' and p.pty in C_BUFFERS:
                # the C side writes the elements: make the array unique first (copy-on-write)
                args.append(f"{mangle(p.pty)}_unique({v})->data")
            elif p.mode == 'inout':
                args.append(v)
            elif p.pty == 'str':
                c = f"{p.name}_c"
                pre.append(f"char* {c}_copy; const char* {c} = tern_cstr_view({v}, &{c}_copy);")
                post.append(f"free({c}_copy);")
                args.append(c)
            elif p.pty in C_BUFFERS:
                args.append(f"({v})->data")
            else:
                args.append(v)
        call = f"{callee}({', '.join(args)})"
        body = pre[:]
        if f.ret == 'void':
            body += [call + ';'] + post
        elif self.is_cstruct(f.ret):
            body += [f"{self.structs[f.ret].cstruct} _r = {call};"] + post + [f"return {self.from_c('_r', f.ret)};"]
        elif f.ret == 'str':
            keep = ["free((void*)_r);"] if getattr(f, 'ret_owned', False) else []   # `take str`: ours to free
            body += [f"const char* _r = {call};"] + post + \
                    ["Str_t* _s = _r ? str_from(_r, (int64_t)strlen(_r)) : TERN_EMPTY_STR;"] + keep + ["return _s;"]
        else:
            body += [f"{self.ctype(f.ret)} _r = ({self.ctype(f.ret)})({call});"] + post + ["return _r;"]
        return self.fn_sig(f) + " {\n" + '\n'.join('    ' + b for b in body) + "\n}"

    # ---- being called from C: `export fn` and library builds (`ternc build --lib`)
    def can_fail(self, name, visiting=None):
        """Can calling this function end in a runtime error (bad index, missing key, division
        by zero, pop() of []...)? Exported functions that can't skip the error-catching setup."""
        memo = self.__dict__.setdefault('_can_fail', {})
        if name in memo:
            return memo[name]
        f = self.fns.get(name)
        if f is None:
            return name in PANICKY_BUILTINS
        if f.body is None:
            return False                      # C code doesn't raise Tern runtime errors
        visiting = visiting or set()
        if name in visiting:
            return False                      # a cycle adds no new ways to fail
        visiting.add(name)

        def fails(x):
            if isinstance(x, (list, tuple)):
                return any(fails(y) for y in x)
            if isinstance(x, dict):
                return any(fails(y) for y in x.values())
            if not isinstance(x, N):
                return False
            k = x.kind
            if k in ('index', 'slice', 'match', 'callv'):
                return True
            if k == 'bin' and x.op in ('/', '%') and x.ty == 'int':
                return True
            if k == 'fill' and not (x.n.kind == 'lit' and x.n.v >= 0):
                return True
            if k == 'call' and self.can_fail(x.fn, visiting):
                return True
            return any(fails(v) for kk, v in x.__dict__.items() if kk not in ('ty', 'var', 'v', 'v2', 'handler'))

        r = fails(f.body)
        visiting.discard(name)
        memo[name] = r
        return r

    def exports(self):
        return [f for f in self.fns.values() if getattr(f, 'export', False)]

    def export_c_sig(self, f):
        """The C prototype a host program sees (str results are malloc'd: free with tern_free)."""
        ret = 'char*' if f.ret == 'str' else c_return_type(f.ret)
        params = ', '.join(f"{c_param_type(p.pty, 'let')} {p.name}" for p in f.params) or 'void'
        return f"{ret} {f.name}({params})"

    def lib_entry_points(self):
        """Library builds have no main(): the runtime starts on the first call into it, on
        whatever thread makes it (portable mode), and a runtime error inside an exported
        function returns to the caller (see tern_last_error) instead of ending the process."""
        out = ["""
#if defined(__wasm__)
#define TERN_EXPORT(n) __attribute__((export_name(n), visibility("default"), used))
#else
#define TERN_EXPORT(n) __attribute__((visibility("default"), used))
#endif
static __thread char tern_last_err[256];
static bool tern_lib_ready;
#ifdef TERN_NO_THREADS
static void tern_lib_enter(void) {
    if (!tern_lib_ready) { tern_lib_ready = true; tern_init(); tern_init_chars(); tern_init_lits(); }
}
#else
static pthread_once_t tern_lib_once = PTHREAD_ONCE_INIT;
static void tern_lib_start(void) {
    tern_init(); tern_init_chars(); tern_init_lits();
    __atomic_store_n(&tern_lib_ready, true, __ATOMIC_RELEASE);
}
static inline void tern_lib_enter(void) {      // after the first call: one load, no call
    if (TERN_UNLIKELY(!__atomic_load_n(&tern_lib_ready, __ATOMIC_ACQUIRE))) pthread_once(&tern_lib_once, tern_lib_start);
}
#endif
TERN_EXPORT("tern_last_error") const char* tern_last_error(void) { return tern_last_err[0] ? tern_last_err : NULL; }
TERN_EXPORT("tern_free") void tern_free(void* p) { free(p); }
TERN_EXPORT("tern_alloc") void* tern_alloc(int64_t n) { return malloc(n > 0 ? (size_t)n : 1); }
TERN_EXPORT("tern_stats") void tern_stats(void) { tern_finish(); }
"""]
        for f in self.exports():
            pre, args, post, strs = [], [], [], []
            for p in f.params:
                if p.pty == 'str':
                    v = f"{p.name}_s"
                    strs.append(v)
                    pre.append(f"{v} = {p.name} ? str_from({p.name}, (int64_t)strlen({p.name})) : TERN_EMPTY_STR;")
                    post.append(f"rl_s({v}); {v} = NULL;")
                    args.append(v)
                else:
                    args.append(p.name)
            call = f"{cfn(f.name)}({', '.join(args)})"
            if f.ret == 'void':
                body = [call + ';']
                decl, ret = [], []
            else:
                cret = 'char*' if f.ret == 'str' else c_return_type(f.ret)
                decl = [f"{cret} _out = 0;"]
                if f.ret == 'str':
                    body = [f"Str_t* _r = {call};", "_out = tern_cstr(_r);", "rl_s(_r);"]
                else:
                    body = [f"_out = {call};"]
                ret = ["return _out;"]
            if not self.can_fail(f.name):
                # can't fail: no error bookkeeping, just the call
                lines = [f'TERN_EXPORT("{f.name}") {self.export_c_sig(f)} {{',
                         "    tern_lib_enter();",
                         *['    ' + d for d in decl],
                         *[f"    Str_t* {v};" for v in strs],
                         *['    ' + x for x in pre + body + post],
                         *['    ' + r for r in ret],
                         "}"]
                out.append('\n'.join(lines))
                continue
            lines = [f'TERN_EXPORT("{f.name}") {self.export_c_sig(f)} {{',
                     "    tern_lib_enter();",
                     "    tern_last_err[0] = 0;",
                     *['    ' + d for d in decl],
                     *[f"    Str_t* volatile {v} = NULL;" for v in strs],   # released if a runtime error unwinds
                     "    tern_jmp_buf _jb, *_saved = tern_catch;",
                     "    tern_catch = &_jb;",
                     "    if (!tern_setjmp(_jb)) {",
                     *['        ' + x for x in pre + body + post],
                     "    } else {",
                     '        snprintf(tern_last_err, sizeof tern_last_err, "%s", tern_panic_msg);',
                     *[f"        if ({v}) rl_s({v});" for v in strs],
                     "    }",
                     "    tern_catch = _saved;",
                     *['    ' + r for r in ret],
                     "}"]
            out.append('\n'.join(lines))
        return out

    def c_header(self, name):
        guard = 'TERN_' + ''.join(ch.upper() if ch.isalnum() else '_' for ch in name) + '_H'
        lines = [f"// {name}.h: generated by ternc. Functions exported from a Tern library.",
                 f"#ifndef {guard}", f"#define {guard}",
                 "#include <stdint.h>", "#include <stdbool.h>",
                 "#ifdef __cplusplus", 'extern "C" {', "#endif", ""]
        for f in self.exports():
            notes = (["can fail: check tern_last_error()"] if self.can_fail(f.name) else []) + \
                    (["returns a malloc'd string: free it with tern_free()"] if f.ret == 'str' else [])
            lines.append(self.export_c_sig(f) + ';' + ('   // ' + '; '.join(notes) if notes else ''))
        lines += ["",
                  "// After a call to a function marked \"can fail\": the message of its runtime error, or NULL.",
                  "// (A runtime error returns 0 / NULL / false from the call instead of ending the process.)",
                  "const char* tern_last_error(void);",
                  "void tern_free(void* p);",
                  "void* tern_alloc(int64_t n);",
                  "void tern_stats(void);      // print memory statistics (builds made with TERN_STATS=1)",
                  "", "#ifdef __cplusplus", "}", "#endif", f"#endif", ""]
        return '\n'.join(lines)
