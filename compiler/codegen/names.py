# Part of ternc, the Tern compiler. See compiler/__init__.py for the layout.
import os

from ..types import *  # noqa: F401,F403

# ============================================================== C code generation
#
# Arrays are refcounted, copy-on-write heap blocks; structs are plain C structs
# (copying one retains its array fields). Read-only parameters are passed
# *borrowed* (no refcount traffic): exclusivity guarantees nobody can mutate or
# free the value during the call, which is the job lifetimes do in Rust.

def mangle(t):
    if t in ('int', 'float', 'bool', 'str', 'ptr'):
        return t[0]
    if is_arr(t):
        return 'A' + mangle(elem(t))
    if is_map(t):
        k, v = map_kv(t)
        return 'M' + mangle(k) + '_' + mangle(v) + '_'
    if is_fn(t):                          # fn(int,mut [str])bool -> Fli_mAs_Rb_
        modes, types, ret = fn_parts(t)
        letter = {'let': 'l', 'inout': 'm', 'sink': 't'}
        return 'F' + ''.join(letter[m] + mangle(x) + '_' for m, x in zip(modes, types)) + \
            'R' + ('v' if ret == 'void' else mangle(ret)) + '_'
    if is_handle(t):                      # chan[int] -> Hci_, task[void] -> Htv_
        k, inner = handle_parts(t)
        return 'H' + k[0] + ('v' if inner == 'void' else mangle(inner)) + '_'
    return 'S' + t.replace('.', '__')


C_RESERVED = set('''auto break case char const continue default do double else enum extern float for goto if
inline int long register restrict return short signed sizeof static struct switch typedef union unsigned void
volatile while bool true false asm typeof errno stdin stdout stderr assert offsetof NULL EOF
_Alignas _Alignof _Atomic _Bool _Complex _Generic _Imaginary _Noreturn _Static_assert _Thread_local'''.split())


def cf(name):
    """C name of a struct field, enum variant, or captured variable: Tern names that are C
    keywords or reserved identifiers (`static`, `default`, `__x`) get a trailing `_`."""
    if name in C_RESERVED or name.startswith('__') or (name[:1] == '_' and name[1:2].isupper()):
        return name + '_'
    return name


def cfn(name):
    """C name of a Tern function (module names use `.`)."""
    return 'tn_' + name.replace('.', '__')


def c_bytes(text):
    """A C string literal for the UTF-8 bytes of text, plus its byte length."""
    data = text.encode('utf-8')
    out = []
    for b in data:
        ch = chr(b)
        if ch == '"' or ch == '\\':
            out.append('\\' + ch)
        elif 32 <= b < 127 and ch != '?':
            out.append(ch)
        else:
            out.append('\\%03o' % b)
    return '"' + ''.join(out) + '"', len(data)


class VarC:
    def __init__(self, name, ty, lv, owned):
        self.name, self.ty, self.lv, self.owned = name, ty, lv, owned
        self.len_expr = None   # C expression holding the length of a fixed-length array


class FnCtx:
    """Variables visible in one C function (a Tern fn or a spawned task body)."""

    def __init__(self, gen, parent=None):
        self.gen = gen
        self.parent = parent
        self.scopes = [[]]
        self.captures = []   # (field name, c type, address expr in parent)
        self.cap_map = {}
        self.unique = set()  # VarC arrays proven uniquely owned here: writes skip the COW check
        self.loops = []      # scope depth at each enclosing loop body, for break/continue

    def declare(self, name, ty, lv, owned):
        v = VarC(name, ty, lv, owned)
        self.scopes[-1].append(v)
        return v

    def lookup(self, name):
        for sc in reversed(self.scopes):
            for v in reversed(sc):
                if v.name == name:
                    return v
        if self.parent is not None:
            if name in self.cap_map:
                return self.cap_map[name]
            pv = self.parent.lookup(name)
            field = f"c{len(self.captures)}_{name}"
            self.captures.append((field, self.gen.ctype(pv.ty) + '*', '&' + pv.lv))
            v = VarC(name, pv.ty, f"(*E->{field})", False)
            self.cap_map[name] = v
            return v
        raise KeyError(name)


class StmtCtx:
    def __init__(self, fx):
        self.fx = fx
        self.pre = []
        self.post = []
