# Part of ternc, the Tern compiler. See compiler/__init__.py for the layout.
import copy

from .errors import CompileError
from .lexer import lex
from .types import HANDLES

# ============================================================== parser

class N:
    def __init__(self, kind, line, **kw):
        self.kind = kind
        self.line = line
        self.ty = None
        self.__dict__.update(kw)


MODES = {'mut': 'inout', 'take': 'sink'}


class Parser:
    BINOPS = [('or',), ('and',), ('==', '!=', '<', '<=', '>', '>=', 'in'), ('|',), ('^',), ('&',), ('<<', '>>', '>>>'),
              ('+', '-'), ('*', '/', '%')]
    COMPOUND = ('+=', '-=', '*=', '/=', '%=', '&=', '|=', '^=', '<<=', '>>=', '>>>=')

    def __init__(self, toks, known_structs=()):
        self.t, self.i = toks, 0
        self.structs = {toks[k + 1].val for k in range(len(toks) - 1)
                        if toks[k].kind == 'kw' and toks[k].val == 'struct'} | set(known_structs)

    def peek(self, k=0):
        return self.t[min(self.i + k, len(self.t) - 1)]

    def at(self, val):
        tk = self.peek()
        return tk.kind in ('sym', 'kw') and tk.val == val

    def at_kind(self, kind):
        return self.peek().kind == kind

    def describe(self, tk):
        return {'newline': 'end of line', 'indent': 'an indented block', 'dedent': 'end of block',
                'eof': 'end of file'}.get(tk.kind, repr(tk.val))

    def eat(self, val=None, kind=None):
        tk = self.peek()
        if val is not None and not self.at(val):
            raise CompileError(tk.line, f"expected `{val}`, found {self.describe(tk)}")
        if kind is not None and tk.kind != kind:
            want = {'newline': 'end of line', 'indent': 'an indented block', 'name': 'a name'}.get(kind, kind)
            raise CompileError(tk.line, f"expected {want}, found {self.describe(tk)}")
        self.i += 1
        return tk

    def accept(self, val):
        if self.at(val):
            self.i += 1
            return True
        return False

    def program(self):
        structs, fns = {}, {}
        self.imports = []          # (line, module, alias or None, [names] or None)
        self.consts = {}           # const NAME = value (folded by the module loader)
        while not self.at_kind('eof'):
            if self.at_kind('newline'):
                self.i += 1
            elif self.at('import'):            # import json
                line = self.eat('import').line
                mod = self.eat(kind='name').val
                self.imports.append((line, mod, mod, None))
                self.eat(kind='newline')
            elif self.at('from'):              # from http import Request, serve
                line = self.eat('from').line
                mod = self.eat(kind='name').val
                self.eat('import')
                names = [self.eat(kind='name').val]
                while self.accept(','):
                    names.append(self.eat(kind='name').val)
                self.imports.append((line, mod, None, names))
                self.eat(kind='newline')
            elif self.at('struct'):
                st = self.struct()
                if st.name in structs:
                    raise CompileError(st.line, f"`{st.name}` is defined twice")
                structs[st.name] = st
            elif self.at('enum'):
                en = self.enum()
                if en.name in structs:
                    raise CompileError(en.line, f"`{en.name}` is defined twice")
                structs[en.name] = en
            elif self.at('const'):             # const MAX_USERS = 100
                c = self.const()
                if c.name in structs or c.name in fns or c.name in self.consts:
                    raise CompileError(c.line, f"`{c.name}` is defined twice")
                self.consts[c.name] = c
            elif self.at('fn'):
                self.add_fn(fns, self.fn())
            elif self.at('export'):            # export fn f(...): callable from C (and JS, on wasm)
                self.eat('export')
                if not self.at('fn'):
                    raise CompileError(self.peek().line, "`export` goes before `fn`")
                f = self.fn()
                f.export = True
                self.add_fn(fns, f)
            elif self.at('extern'):
                for item in self.extern():
                    if item.kind == 'struct':
                        if item.name in structs:
                            raise CompileError(item.line, f"`{item.name}` is defined twice")
                        structs[item.name] = item
                    else:
                        self.add_fn(fns, item)
            else:
                raise CompileError(self.peek().line, "expected `fn`, `struct`, `enum`, `const`, or `extern` at the top level")
        for name in self.consts:
            if name in structs or name in fns:
                raise CompileError(self.consts[name].line, f"`{name}` is defined twice")
        return structs, fns

    def const(self):
        line = self.eat('const').line
        name = self.eat(kind='name').val
        annot = None
        if self.accept(':'):
            annot = self.type()
        self.eat('=')
        e = self.expr()
        self.eat(kind='newline')
        return N('const', line, name=name, annot=annot, expr=e)

    def add_fn(self, fns, f):
        if f.name in fns:
            raise CompileError(f.line, f"function `{f.name}` is defined twice")
        fns[f.name] = f

    def extern(self):
        """extern "hdr.h" source "impl.c" link "m":   then indented signatures:
               fn name(params) ret [= "c_name"]
        The header is optional; without one, ternc declares each function itself."""
        line = self.eat('extern').line
        ext = N('extern', line, header=None, sources=[], links=[])
        if self.at_kind('str'):
            ext.header = self.eat().val
        while self.at_kind('name') and self.peek().val in ('source', 'link'):
            what = self.eat().val
            if not self.at_kind('str'):
                raise CompileError(self.peek().line, f"`{what}` needs a quoted file or library name")
            (ext.sources if what == 'source' else ext.links).append(self.eat().val)
        self.eat(':')
        self.eat(kind='newline')
        self.eat(kind='indent')
        fns = []
        while not self.at_kind('dedent'):
            if self.at_kind('newline') or self.accept('pass'):
                if self.at_kind('newline'):
                    self.i += 1
                continue
            if self.at('struct'):                 # struct Rect = "SDL_Rect":  a C struct, by fields
                fns.append(self.extern_struct(ext))
                continue
            if not self.at('fn'):
                raise CompileError(self.peek().line, "an `extern` block holds `fn` signatures (no bodies) and `struct`s")
            fline, name, params = self.fn_head()
            ret, owned = 'void', False
            if self.accept('take'):          # fn strdup(s: str) take str: Tern frees the C string
                owned = True
            if not self.at_kind('newline') and not self.at('='):
                ret = self.type()
            cname = name
            if self.accept('='):
                if not self.at_kind('str'):
                    raise CompileError(self.peek().line, 'after `=`, write the C function name in quotes: `= "c_name"`')
                cname = self.eat().val
            self.eat(kind='newline')
            fns.append(N('fn', fline, name=name, params=params, ret=ret, body=None, extern=ext, cname=cname,
                         ret_owned=owned))
        self.eat(kind='dedent')
        ext.fns = fns
        return fns

    def extern_struct(self, ext):
        """struct Rect = "SDL_Rect":  then fields. A Tern struct that crosses to C as the C struct
        (the name in quotes, default: the same name); fields convert one by one, so with a header
        a Tern `int` field fills a C `int`, `float` a C `float`, and so on."""
        line = self.eat('struct').line
        name = self.eat(kind='name').val
        cname = name
        if self.accept('='):
            if not self.at_kind('str'):
                raise CompileError(self.peek().line, 'after `=`, write the C struct type in quotes: `= "SDL_Rect"`')
            cname = self.eat().val
        self.eat(':')
        self.eat(kind='newline')
        self.eat(kind='indent')
        fields = []
        while not self.at_kind('dedent'):
            if self.at_kind('newline'):
                self.i += 1
                continue
            names = [self.eat(kind='name').val]
            while self.accept(','):
                names.append(self.eat(kind='name').val)
            self.eat(':')
            t = self.type()
            fields.extend((nm, t) for nm in names)
            self.eat(kind='newline')
        self.eat(kind='dedent')
        return N('struct', line, name=name, fields=fields, cstruct=cname, extern=ext)

    def type(self):
        if self.at('fn'):                      # fn(int, mut Point) bool   /   fn(str)
            self.eat('fn')
            self.eat('(')
            parts = []
            while not self.at(')'):
                mode = ''
                for kw in MODES:
                    if self.accept(kw):
                        mode = kw + ' '
                parts.append(mode + self.type())
                if not self.at(')'):
                    self.eat(',')
            self.eat(')')
            ret = ''
            if self.at_kind('name') or self.at('[') or self.at('{') or self.at('fn') and self.peek(1).val == '(':
                ret = self.type()
            return 'fn(' + ','.join(parts) + ')' + ret
        if self.accept('['):
            t = self.type()
            self.eat(']')
            return '[' + t + ']'
        if self.accept('{'):
            k = self.type()
            self.eat(':')
            v = self.type()
            self.eat('}')
            return '{' + k + ':' + v + '}'
        name = self.eat(kind='name').val
        if self.accept('.'):                   # http.Request
            name += '.' + self.eat(kind='name').val
        elif name in HANDLES and self.at('['):  # chan[int], task[str], shared[App]
            self.eat('[')
            inner = self.type()
            self.eat(']')
            return name + '[' + inner + ']'
        return name

    def struct(self):
        line = self.eat('struct').line
        name = self.eat(kind='name').val
        self.eat(':')
        self.eat(kind='newline')
        self.eat(kind='indent')
        fields = []
        while not self.at_kind('dedent'):
            if self.at_kind('newline'):
                self.i += 1
                continue
            names = [self.eat(kind='name').val]
            while self.accept(','):
                names.append(self.eat(kind='name').val)
            self.eat(':')
            t = self.type()
            fields.extend((nm, t) for nm in names)
            self.eat(kind='newline')
        self.eat(kind='dedent')
        return N('struct', line, name=name, fields=fields)

    def enum(self):
        """enum Shape:  /  Circle(radius: float)  /  Empty"""
        line = self.eat('enum').line
        name = self.eat(kind='name').val
        self.eat(':')
        self.eat(kind='newline')
        self.eat(kind='indent')
        variants = []
        while not self.at_kind('dedent'):
            if self.at_kind('newline'):
                self.i += 1
                continue
            vline = self.peek().line
            vname = self.eat(kind='name').val
            fields = []
            if self.accept('('):
                while not self.at(')'):
                    fname = self.eat(kind='name').val
                    self.eat(':')
                    fields.append((fname, self.type()))
                    if not self.at(')'):
                        self.eat(',')
                self.eat(')')
            if any(v == vname for v, _ in variants):
                raise CompileError(vline, f"enum `{name}` has two variants named `{vname}`")
            variants.append((vname, fields))
            self.eat(kind='newline')
        self.eat(kind='dedent')
        if not variants:
            raise CompileError(line, f"enum `{name}` needs at least one variant")
        return N('enum', line, name=name, fields=[], variants=variants, boxed=set())

    def pattern(self):
        """_  /  42  /  "GET"  /  true  /  Empty  /  Circle(r)  /  Shape.Rect(w, _)"""
        tk = self.peek()
        if tk.kind == 'name' and tk.val == '_':
            self.i += 1
            return ('any', tk.line)
        if tk.kind in ('int', 'float', 'str') or (tk.kind == 'kw' and tk.val in ('true', 'false')) or self.at('-'):
            return ('lit', self.unary(), tk.line)
        parts = [self.eat(kind='name').val]
        while self.accept('.'):
            parts.append(self.eat(kind='name').val)
        binds = []
        if self.accept('('):
            while not self.at(')'):
                binds.append(self.eat(kind='name').val)
                if not self.at(')'):
                    self.eat(',')
            self.eat(')')
        return ('variant', parts[-1], '.'.join(parts[:-1]), binds, tk.line)

    def fn(self):
        line, name, params = self.fn_head()
        # Go style: `fn add(a: int, b: int) int:`  (the older `-> int` still parses)
        ret = 'void'
        if self.accept('->') or not self.at(':'):
            ret = self.type()
        return N('fn', line, name=name, params=params, ret=ret, body=self.block())

    def fn_head(self):
        line = self.eat('fn').line
        name = self.eat(kind='name').val
        self.eat('(')
        params = []
        while not self.at(')'):
            pline = self.peek().line
            pname = self.eat(kind='name').val
            self.eat(':')
            mode = 'let'
            for kw, m in MODES.items():
                if self.accept(kw):
                    mode = m
            params.append(N('param', pline, name=pname, mode=mode, pty=self.type()))
            if not self.at(')'):
                self.eat(',')
        self.eat(')')
        return line, name, params

    def block(self):
        self.eat(':')
        if self.at_kind('newline'):
            self.i += 1
            self.eat(kind='indent')
            stmts = []
            while not self.at_kind('dedent'):
                if self.at_kind('newline'):
                    self.i += 1
                    continue
                stmts.append(self.stmt())
            self.eat(kind='dedent')
            return stmts
        st = self.simple_stmt()
        self.eat(kind='newline')
        return [st]

    def stmt(self):
        tk = self.peek()
        if self.at('if'):
            return self.ifstmt('if')
        if self.at('while'):
            self.i += 1
            cond = self.expr()
            return N('while', tk.line, cond=cond, body=self.block())
        if self.at('for'):
            self.i += 1
            var = self.eat(kind='name').val
            var2 = self.eat(kind='name').val if self.accept(',') else None   # for k, v in m / for i, x in xs
            self.eat('in')
            a = self.expr()
            if var2 is None and self.accept('..'):
                return N('for', tk.line, var=var, lo=a, hi=self.expr(), body=self.block())
            return N('foreach', tk.line, var=var, var2=var2, iter=a, body=self.block())
        if self.at('parallel'):
            self.i += 1
            if self.accept('for'):
                var = self.eat(kind='name').val
                self.eat('in')
                lo = self.expr()
                self.eat('..')
                hi = self.expr()
                task = N('spawnfor', tk.line, var=var, lo=lo, hi=hi, body=self.block())
                return N('scope', tk.line, tasks=[task])
            tasks = []
            for st in self.block():
                if st.kind == 'do':
                    tasks.append(N('spawn', st.line, body=st.body))
                elif st.kind != 'pass':
                    tasks.append(N('spawn', st.line, body=[st]))
            return N('scope', tk.line, tasks=tasks)
        if self.at('do'):
            self.i += 1
            return N('do', tk.line, body=self.block())
        if self.at('const'):
            raise CompileError(tk.line, "`const` goes at the top level of a file; inside a function, write `x = 5`")
        nxt = self.peek(1)
        if self.at('fn') and nxt.kind == 'name':             # a nested function: a closure
            return N('fndecl', tk.line, fn=self.fn())
        if tk.kind == 'name' and tk.val == 'match' and (      # `match` is a soft keyword
                nxt.kind in ('name', 'int', 'float', 'str', 'fstr') or (nxt.kind == 'kw' and nxt.val in ('true', 'false', 'not'))):
            self.i += 1
            subject = self.expr()
            self.eat(':')
            self.eat(kind='newline')
            self.eat(kind='indent')
            arms = []
            while not self.at_kind('dedent'):
                if self.at_kind('newline'):
                    self.i += 1
                    continue
                pat = self.pattern()
                arms.append((pat, self.block()))
            self.eat(kind='dedent')
            return N('match', tk.line, subject=subject, arms=arms)
        st = self.simple_stmt()
        self.eat(kind='newline')
        return st

    def simple_stmt(self):
        tk = self.peek()
        if self.accept('return'):
            e = None if self.at_kind('newline') else self.expr()
            return N('return', tk.line, expr=e)
        for kw in ('break', 'continue', 'pass'):
            if self.accept(kw):
                return N(kw, tk.line)
        if tk.kind == 'name' and self.peek(1).kind == 'sym' and self.peek(1).val == ':':
            self.i += 2
            annot = self.type()
            self.eat('=')
            return N('decl', tk.line, name=tk.val, mutable=True, annot=annot, expr=self.expr())
        e = self.expr()
        if self.accept('='):
            self.check_target(e, tk.line)
            return N('assign', tk.line, target=e, expr=self.expr())
        for op in self.COMPOUND:
            if self.accept(op):
                self.check_target(e, tk.line)
                rhs = N('bin', tk.line, op=op[:-1], l=copy.deepcopy(e), r=self.expr())
                return N('assign', tk.line, target=e, expr=rhs)
        return N('exprstmt', tk.line, expr=e)

    def check_target(self, e, line):
        if e.kind not in ('name', 'field', 'index'):
            raise CompileError(line, "left side of `=` must be a variable, field, or element")

    def ifstmt(self, kw):
        line = self.eat(kw).line
        cond = self.expr()
        then = self.block()
        els = []
        if self.at('elif'):
            els = [self.ifstmt('elif')]
        elif self.accept('else'):
            els = self.block()
        return N('if', line, cond=cond, then=then, els=els)

    def expr(self):
        """An expression: binary operators, then an optional `if cond else other` (Python's order)."""
        e = self.binary(0)
        if self.at('if'):
            self.eat('if')
            cond = self.binary(0)
            if not self.at('else'):
                raise CompileError(self.peek().line, f"`a if cond` needs `else b`: write `a if cond else b`")
            self.eat('else')
            return N('ifexpr', e.line, cond=cond, then=e, els=self.expr())
        return e

    def expr_list(self):
        """`a, b` after `return` or `=`: a tuple without parentheses."""
        e = self.expr()
        if not self.at(','):
            return e
        items = [e]
        while self.accept(','):
            items.append(self.expr())
        return N('tuple', e.line, items=items)

    def binary(self, lvl):
        if lvl == len(self.BINOPS):
            return self.unary()
        left = self.binary(lvl + 1)
        while self.peek().kind in ('sym', 'kw') and self.peek().val in self.BINOPS[lvl]:
            op = self.eat().val
            right = self.binary(lvl + 1)
            if op == '*' and left.kind == 'array' and len(left.items) == 1:
                left = N('fill', left.line, v=left.items[0], n=right)     # [value] * count
            else:
                left = N('bin', left.line, op=op, l=left, r=right)
        return left

    def unary(self):
        tk = self.peek()
        if self.accept('-'):
            return N('neg', tk.line, e=self.unary())
        if self.accept('not'):
            return N('not', tk.line, e=self.unary())
        if self.accept('~'):
            return N('bnot', tk.line, e=self.unary())
        if self.accept('&'):
            e = self.postfix()
            if e.kind not in ('name', 'field', 'index'):
                raise CompileError(tk.line, "`&` needs a variable, field, or element")
            return N('ref', tk.line, place=e)
        return self.postfix()

    def fstring_parts(self, text, line):
        """f"total: {n + 1} items" -> [('lit', 'total: '), ('expr', <n + 1>), ('lit', ' items')]"""
        parts, buf, i = [], [], 0
        while i < len(text):
            ch = text[i]
            if ch in '{}' and text[i:i + 2] in ('{{', '}}'):
                buf.append(ch)
                i += 2
            elif ch == '{':
                j = text.find('}', i)
                if j < 0:
                    raise CompileError(line, "f-string has `{` without a closing `}`")
                if buf:
                    parts.append(('lit', ''.join(buf)))
                    buf = []
                toks = lex(text[i + 1:j])
                for t in toks:
                    t.line = line
                sub = Parser(toks)
                sub.structs = self.structs
                e = sub.expr()
                if not sub.at_kind('newline') and not sub.at_kind('eof'):
                    raise CompileError(line, f"can't read `{text[i + 1:j]}` inside the f-string")
                parts.append(('expr', e))
                i = j + 1
            elif ch == '}':
                raise CompileError(line, "f-string has `}` without an opening `{` (write `}}` for a brace)")
            else:
                buf.append(ch)
                i += 1
        if buf:
            parts.append(('lit', ''.join(buf)))
        return parts

    def args(self):
        self.eat('(')
        pos, kw = [], {}
        while not self.at(')'):
            if self.at_kind('name') and self.peek(1).kind == 'sym' and self.peek(1).val == '=':
                name = self.eat().val
                self.eat('=')
                kw[name] = self.expr()
            else:
                if kw:
                    raise CompileError(self.peek().line, "positional arguments must come before named ones")
                pos.append(self.expr())
            if not self.at(')'):
                self.eat(',')
        self.eat(')')
        return pos, kw

    def postfix(self):
        e = self.primary()
        while True:
            if self.accept('.'):
                name = self.eat(kind='name').val
                if self.at('('):
                    pos, kw = self.args()
                    e = N('method', e.line, obj=e, name=name, args=pos, kw=kw)
                else:
                    e = N('field', e.line, obj=e, name=name)
            elif self.accept('['):
                if self.accept('..'):                 # xs[..hi] / xs[..]
                    hi = None if self.at(']') else self.expr()
                    self.eat(']')
                    e = N('slice', e.line, obj=e, lo=None, hi=hi)
                    continue
                idx = self.expr()
                if self.accept('..'):                 # xs[lo..hi] / xs[lo..]
                    hi = None if self.at(']') else self.expr()
                    self.eat(']')
                    e = N('slice', e.line, obj=e, lo=idx, hi=hi)
                    continue
                self.eat(']')
                e = N('index', e.line, obj=e, idx=idx)
            elif self.at('(') and e.kind == 'name':
                pos, kw = self.args()
                if e.name in self.structs:
                    e = N('new', e.line, struct=e.name, fields=kw, pos=pos)
                else:
                    e = N('call', e.line, fn=e.name, args=pos, kw=kw)
            elif self.at('('):                        # calling a function value: fs[i](x), make()(x)
                pos, kw = self.args()
                if kw:
                    raise CompileError(e.line, "named arguments are only for building structs")
                e = N('callv', e.line, callee=e, args=pos)
            else:
                return e

    def lambda_(self, line):
        """fn(x) x * k   /   fn(a: int, b: int) a + b   /   fn(p: mut Point) scale(&p, 2)
        One expression, whose value is the result. Parameter types can be left out when
        the context gives them (a typed variable, a parameter, a field)."""
        self.eat('(')
        params = []
        while not self.at(')'):
            pline = self.peek().line
            pname = self.eat(kind='name').val
            mode, pty = None, None
            if self.accept(':'):
                mode = 'let'
                for kw, m in MODES.items():
                    if self.accept(kw):
                        mode = m
                pty = self.type()
            params.append(N('param', pline, name=pname, mode=mode, pty=pty))
            if not self.at(')'):
                self.eat(',')
        self.eat(')')
        body = self.expr()
        return N('lambda', line, params=params, body=body)

    def primary(self):
        tk = self.eat()
        if tk.kind in ('int', 'float', 'str'):
            return N('lit', tk.line, v=tk.val, lk=tk.kind)
        if tk.kind == 'fstr':
            return N('fstr', tk.line, parts=self.fstring_parts(tk.val, tk.line))
        if tk.kind == 'kw' and tk.val in ('true', 'false'):
            return N('lit', tk.line, v=tk.val == 'true', lk='bool')
        if tk.kind == 'kw' and tk.val == 'null':
            return N('lit', tk.line, v=None, lk='ptr')
        if tk.kind == 'kw' and tk.val == 'fn':
            return self.lambda_(tk.line)
        if tk.kind == 'name':
            return N('name', tk.line, name=tk.val)
        if tk.kind == 'sym' and tk.val == '{':
            items = []
            while not self.at('}'):
                k = self.expr()
                self.eat(':')
                items.append((k, self.expr()))
                if not self.at('}'):
                    self.eat(',')
            self.eat('}')
            return N('map', tk.line, items=items)
        if tk.kind == 'sym' and tk.val == '[':
            items = []
            while not self.at(']'):
                items.append(self.expr())
                if not self.at(']'):
                    self.eat(',')
            self.eat(']')
            return N('array', tk.line, items=items)
        if tk.kind == 'sym' and tk.val == '(':
            e = self.expr()
            self.eat(')')
            return e
        if tk.kind == 'indent':
            raise CompileError(tk.line, "unexpected indentation: this line is indented more than the block it is in")
        raise CompileError(tk.line, f"unexpected {self.describe(tk)}")
