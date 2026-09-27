# Part of ternc, the Tern compiler. See compiler/__init__.py for the layout.

PRIMS = {'int', 'float', 'bool', 'str', 'ptr'}   # ptr: an opaque C pointer (FFI handles)
# builtin name -> parameter modes (None = variadic, all read-only)
BUILTINS = {'print': None, 'len': ['let'], 'push': ['inout', 'sink'], 'pop': ['inout'], 'chr': ['let'], 'copy': ['let'],
            'float': ['let'], 'int': ['let'], 'sqrt': ['let'], 'abs': ['let'],
            'min': ['let', 'let'], 'max': ['let', 'let'],
            # strings
            'str': ['let'], 'join': ['let', 'let'], 'split': ['let', 'let'], 'find': ['let', 'let'],
            'contains': ['let', 'let'], 'starts_with': ['let', 'let'], 'ends_with': ['let', 'let'],
            'replace': ['let', 'let', 'let'], 'trim': ['let'], 'upper': ['let'], 'lower': ['let'],
            'to_int': ['let', 'let'], 'to_float': ['let', 'let'], 'byte': ['let', 'let'],
            'repeat': ['let', 'let'],
            # maps
            'get': ['let', 'let', 'let'], 'remove': ['inout', 'let'], 'keys': ['let'], 'values': ['let'],
            # web
            'is_null': ['let'],
            # functions over arrays, taking a function value
            'map': ['let', 'let'], 'filter': ['let', 'let'], 'sort_by': ['let', 'let'],
            'url_decode': ['let'], 'json_quote': ['let'], 'http.serve': None,
            'json.encode': ['let'], 'json.decode': ['let', 'inout'],
            'db.query_into': ['let', 'let', 'let', 'inout']}
# standard-library functions implemented in the runtime: name -> (param types, result, C call)
STD_FNS = {
    'fs.read': (['str'], 'str', 'tern_fs_read({0})'),
    'fs.write': (['str', 'str'], 'bool', 'tern_fs_write({0}, {1}, false)'),
    'fs.append': (['str', 'str'], 'bool', 'tern_fs_write({0}, {1}, true)'),
    'fs.exists': (['str'], 'bool', 'tern_fs_exists({0})'),
    'fs.remove': (['str'], 'bool', 'tern_fs_remove({0})'),
    'fs.mkdir': (['str'], 'bool', 'tern_fs_mkdir({0})'),
    'fs.list': (['str'], '[str]', '((As_t*)tern_fs_list({0}))'),
    'os.env': (['str', 'str'], 'str', 'tern_os_env({0}, {1})'),
    'os.args': ([], '[str]', '((As_t*)tern_os_args())'),
    'os.exit': (['int'], 'void', '(fflush(stdout), exit((int){0}))'),
    'time.now': ([], 'float', 'tern_time_now()'),
    'time.now_ms': ([], 'int', 'tern_time_now_ms()'),
    'time.sleep': (['int'], 'void', 'tern_time_sleep({0})'),
    'math.sqrt': (['float'], 'float', 'sqrt({0})'), 'math.floor': (['float'], 'float', 'floor({0})'),
    'math.ceil': (['float'], 'float', 'ceil({0})'), 'math.round': (['float'], 'float', 'round({0})'),
    'math.log': (['float'], 'float', 'log({0})'), 'math.exp': (['float'], 'float', 'exp({0})'),
    'math.sin': (['float'], 'float', 'sin({0})'), 'math.cos': (['float'], 'float', 'cos({0})'),
    'math.tan': (['float'], 'float', 'tan({0})'), 'math.pow': (['float', 'float'], 'float', 'pow({0}, {1})'),
    'math.pi': ([], 'float', 'M_PI'),
    'random.int': (['int', 'int'], 'int', 'tern_rand_int({0}, {1})'),
    'random.float': ([], 'float', 'tern_rand_float()'),
    'db.open': (['str'], 'db.Db', '((Sdb__Db_t){{ .handle = tern_db_open({0}) }})'),
    'db.exec': (['db.Db', 'str', '[str]'], 'int', 'tern_db_exec(({0}).handle, {1}, (StrArr_t*){2})'),
    'db.query': (['db.Db', 'str', '[str]'], '[{str:str}]', 'tern_db_query(({0}).handle, {1}, (StrArr_t*){2})'),
}
BUILTINS.update({name: ['let'] * len(spec[0]) for name, spec in STD_FNS.items()})

STR_FNS = {'find': (['str', 'str'], 'int'), 'contains': (['str', 'str'], 'bool'),
           'starts_with': (['str', 'str'], 'bool'), 'ends_with': (['str', 'str'], 'bool'),
           'replace': (['str', 'str', 'str'], 'str'), 'trim': (['str'], 'str'), 'upper': (['str'], 'str'),
           'lower': (['str'], 'str'), 'to_int': (['str', 'int'], 'int'), 'to_float': (['str', 'float'], 'float'),
           'byte': (['str', 'int'], 'int'), 'repeat': (['str', 'int'], 'str'),
           'split': (['str', 'str'], '[str]'), 'join': (['str', '[str]'], 'str'),
           'url_decode': (['str'], 'str'), 'json_quote': (['str'], 'str')}


# Types that can cross the C boundary (extern / export): Tern type -> C type
C_SCALARS = {'int': 'int64_t', 'float': 'double', 'bool': 'bool', 'ptr': 'void*'}
C_BUFFERS = {'[int]': 'int64_t', '[float]': 'double'}      # passed as a pointer to the data


def c_callback_ok(t):
    """A function value passed to C as a callback: plain values in and out."""
    if not is_fn(t):
        return False
    modes, types, ret = fn_parts(t)
    return all(m == 'let' and x in C_SCALARS for m, x in zip(modes, types)) and (ret == 'void' or ret in C_SCALARS)


def c_callback_type(t):
    """fn(int, float) bool -> 'bool (*)(void*, int64_t, double)': C calls it with the user-data pointer first."""
    modes, types, ret = fn_parts(t)
    return f"{c_return_type(ret)} (*)({', '.join(['void*'] + [C_SCALARS[x] for x in types])})"


def c_param_type(t, mode):
    """C type of an extern parameter, or None if t can't cross the C boundary."""
    if mode == 'let' and c_callback_ok(t):
        return c_callback_type(t) + ', void*'
    if mode == 'let':
        if t in C_SCALARS:
            return C_SCALARS[t]
        if t == 'str':
            return 'const char*'
        if t in C_BUFFERS:
            return f"const {C_BUFFERS[t]}*"
    elif mode == 'inout':
        if t in C_SCALARS:
            return C_SCALARS[t] + '*'
        if t in C_BUFFERS:
            return C_BUFFERS[t] + '*'
    return None


def c_return_type(t):
    if t == 'void':
        return 'void'
    if t == 'str':
        return 'const char*'
    return C_SCALARS.get(t)


def is_arr(t):
    return t.startswith('[')


def is_map(t):
    return t.startswith('{')


def map_kv(t):
    """'{str:[int]}' -> ('str', '[int]')"""
    depth = 0
    for i, ch in enumerate(t[1:-1], 1):
        if ch in '[{':
            depth += 1
        elif ch in ']}':
            depth -= 1
        elif ch == ':' and depth == 0:
            return t[1:i], t[i + 1:-1]
    raise ValueError(t)


def is_heap(t):
    """Types stored as refcounted heap blocks (compressed references inside structs)."""
    return is_arr(t) or t == 'str' or is_map(t) or is_fn(t)


# Function types are strings too: 'fn(int,mut Point)bool', 'fn(str)' (no result).
FN_MODES = {'': 'let', 'mut': 'inout', 'take': 'sink'}


def is_fn(t):
    return t.startswith('fn(')


def split_top(inner):
    """'int,[str],fn(int,int)bool' -> ['int', '[str]', 'fn(int,int)bool']"""
    parts, depth, cur = [], 0, ''
    for ch in inner:
        if ch in '([{':
            depth += 1
        elif ch in ')]}':
            depth -= 1
        if ch == ',' and depth == 0:
            parts.append(cur)
            cur = ''
        else:
            cur += ch
    if cur:
        parts.append(cur)
    return parts


def fn_parts(t):
    """'fn(int,mut Point)bool' -> (['let', 'inout'], ['int', 'Point'], 'bool')"""
    depth = 0
    for i, ch in enumerate(t):
        if ch in '([{':
            depth += 1
        elif ch in ')]}':
            depth -= 1
            if depth == 0:
                break
    inner, ret = t[3:i], t[i + 1:] or 'void'
    modes, types = [], []
    for p in split_top(inner):
        word, _, rest = p.partition(' ')
        if rest and word in FN_MODES:
            modes.append(FN_MODES[word])
            types.append(rest)
        else:
            modes.append('let')
            types.append(p)
    return modes, types, ret


def fn_type(modes, types, ret):
    word = {v: k for k, v in FN_MODES.items()}
    parts = [(word[m] + ' ' if word[m] else '') + t for m, t in zip(modes, types)]
    return 'fn(' + ','.join(parts) + ')' + ('' if ret == 'void' else ret)


def elem(t):
    return t[1:-1]


def compat(a, b):
    if a == b or a == '?' or b == '?':
        return True
    if is_fn(a) and is_fn(b) and ('?' in a or '?' in b):      # fn(int)? : any result type
        ma, ta, ra = fn_parts(a)
        mb, tb, rb = fn_parts(b)
        return ma == mb and len(ta) == len(tb) and all(compat(x, y) for x, y in zip(ta, tb)) and compat(ra, rb)
    return False


class Var:
    counter = 0

    def __init__(self, name, ty, mutable, kind, line):
        Var.counter += 1
        self.id = Var.counter
        self.name, self.ty, self.mutable, self.kind, self.line = name, ty, mutable, kind, line


def place_path(e):
    """`a.b[i].c` -> ('a', ('b', '*', 'c')); None if not a place."""
    segs = []
    while e.kind in ('field', 'index'):
        segs.append(e.name if e.kind == 'field' else '*')
        e = e.obj
    if e.kind != 'name':
        return None
    return e.name, tuple(reversed(segs))


def root_index(e):
    """For `x[i]...`, the index node applied directly to the root variable."""
    idx = None
    while e.kind in ('field', 'index'):
        if e.kind == 'index' and e.obj.kind == 'name':
            idx = e.idx
        e = e.obj
    return idx


def overlaps(p, q):
    if p[0] != q[0]:
        return False
    return all(a == b or a == '*' or b == '*' for a, b in zip(p[1], q[1]))


def show(e):
    if e.kind == 'name':
        return e.name
    if e.kind == 'field':
        return show(e.obj) + '.' + e.name
    if e.kind == 'index':
        return show(e.obj) + '[' + (e.idx.name if e.idx.kind == 'name' else '..') + ']'
    return '...'


def always_returns(stmts):
    if not stmts:
        return False
    last = stmts[-1]
    if last.kind == 'return':
        return True
    if last.kind == 'if':
        return always_returns(last.then) and always_returns(last.els)
    if last.kind == 'match':        # exhaustive (set by the checker) and every arm returns
        return getattr(last, 'exhaustive', False) and all(always_returns(body) for _, body in last.arms)
    return False


def is_enum_node(node):
    return node is not None and node.kind == 'enum'
