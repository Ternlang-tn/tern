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
            'db.query_into': ['let', 'let', 'let', 'inout'],
            # tasks (handle methods: ch.send(v) is task.send(ch, v), and so on)
            'task.spawn': ['let'], 'task.channel': ['let'], 'task.shared': ['let'], 'task.blocking': ['let'],
            'task.yield_now': [], 'task.sleep': ['let'],
            'task.send': ['let', 'let'], 'task.recv': ['let'], 'task.next': ['let', 'inout'],
            'task.try_recv': ['let', 'inout'], 'task.recv_timeout': ['let', 'inout', 'let'],
            'task.close': ['let'], 'task.select': ['let', 'inout', 'let'],
            'task.join': ['let'], 'task.done': ['let'], 'task.cancel': ['let'],
            'task.get': ['let'], 'task.set': ['let', 'let'], 'task.update': ['let', 'let']}
TASK_FNS = {n for n in BUILTINS if n.startswith('task.')}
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
    # net: TCP for tasks (runtime/net.h); a Conn / Listener is its socket's fd
    'net.listen': (['int'], 'net.Listener', '((Snet__Listener_t){{ .fd = tern_net_listen(NULL, {0}, {line}) }})'),
    'net.listen_on': (['str', 'int'], 'net.Listener', '((Snet__Listener_t){{ .fd = tern_net_listen({0}, {1}, {line}) }})'),
    'net.port': (['net.Listener'], 'int', 'tern_net_port(({0}).fd)'),
    'net.accept': (['net.Listener'], 'net.Conn', '((Snet__Conn_t){{ .fd = tern_net_accept(({0}).fd, {line}) }})'),
    'net.stop': (['net.Listener'], 'void', 'tern_net_close(({0}).fd)'),
    'net.connect': (['str', 'int'], 'net.Conn', '((Snet__Conn_t){{ .fd = tern_net_connect({0}, {1}) }})'),
    'net.ok': (['net.Conn'], 'bool', '(({0}).fd >= 0)'),
    'net.error': ([], 'str', 'tern_net_error()'),
    'net.read': (['net.Conn', 'int'], 'str', 'tern_net_read(({0}).fd, {1}, {line})'),
    'net.read_line': (['net.Conn'], 'str', 'tern_net_read_line(({0}).fd, {line})'),
    'net.read_exact': (['net.Conn', 'int'], 'str', 'tern_net_read_exact(({0}).fd, {1}, {line})'),
    'net.write': (['net.Conn', 'str'], 'bool', 'tern_net_write(({0}).fd, {1}, {line})'),
    'net.close': (['net.Conn'], 'void', 'tern_net_close(({0}).fd)'),
    'net.peer': (['net.Conn'], 'str', 'tern_net_peer(({0}).fd)'),
}

# web: the framework's C side (runtime/web.h), called from std/web.tn (the `_` ones are
# private to it). The glue that calls Tern handlers is generated by codegen/webgen.py.
_WH, _WWS, _WSSE = 'fn(web.Request)web.Response', 'fn(web.Request,web.Socket)', 'fn(web.Request,web.Stream)'
STD_FNS.update({
    'web._server_new': ([], 'int', 'web_server_new()'),
    'web._server_route': (['int', 'str', 'str', _WH, _WWS, _WSSE], 'void', 'web_server_route({0}, {1}, {2}, {3}, {4}, {5}, {line})'),
    'web._server_listen': (['int', 'str', 'int', _WH], 'int', 'web_server_listen({0}, {1}, {2}, {3}, {line})'),
    'web._server_wait': (['int'], 'void', 'web_server_wait({0}, {line})'),
    'web._server_stop': (['int'], 'void', 'web_server_stop({0}, {line})'),
    'web._header': (['str', 'str'], 'str', 'web_header_get({0}, {1})'),
    'web._param': (['str', 'str'], 'str', 'web_param_get({0}, {1})'),
    'web._param_count': (['str'], 'int', 'web_param_count({0})'),
    'web._param_at': (['str', 'int', 'bool'], 'str', 'web_param_at({0}, {1}, {2})'),
    'web._form': (['str', 'str'], 'str', 'web_form_get({0}, {1})'),
    'web._form_count': (['str'], 'int', 'web_form_count({0})'),
    'web._form_at': (['str', 'int', 'bool'], 'str', 'web_form_part({0}, {1}, {2})'),
    'web._cookie': (['str', 'str'], 'str', 'web_cookie_get({0}, {1})'),
    'web._ct_eq': (['str', 'str'], 'bool', 'web_ct_eq({0}, {1})'),
    'web._ws_accept': (['str'], 'str', 'web_ws_accept({0})'),
    'web._ws_recv': (['int', 'int'], 'str', 'web_ws_recv({0}, {1})'),
    'web._ws_closed': (['int', 'int'], 'bool', 'web_ws_is_closed({0}, {1})'),
    'web._ws_binary': (['int', 'int'], 'bool', 'web_ws_binary({0}, {1})'),
    'web._ws_send': (['int', 'int', 'str', 'int'], 'bool', 'web_ws_send({0}, {1}, {2}, {3})'),
    'web._ws_close': (['int', 'int'], 'void', 'web_ws_close_any({0}, {1})'),
    'web._ws_connect': (['str', 'str'], 'web.Socket',
                        '({{ int64_t _g; int64_t _fd = web_ws_connect({0}, {1}, &_g); (Sweb__Socket_t){{ .fd = _fd, .gen = _g }}; }})'),
    'web._sse_send': (['int', 'int', 'str', 'str', 'bool'], 'bool', 'web_sse_send({0}, {1}, {2}, {3}, {4})'),
    'web._sse_queue': (['int', 'int', 'str'], 'bool', 'web_sse_queue({0}, {1}, {2})'),
    'web._sse_flush': (['int', 'int'], 'bool', 'web_sse_flush({0}, {1})'),
    'web._sse_forward': (['int', 'int', 'chan[str]'], 'bool', 'web_sse_forward({0}, {1}, {2}, {line})'),
    'web._fetch': (['str', 'str', 'str', 'str', 'int'], 'web.Response',
                   '({{ web_cres _c = web_fetch({0}, {1}, {2}, {3}, {4}); (Sweb__Response_t){{ .status = _c.status, '
                   '.content_type = tern_enc(_c.ct), .body = tern_enc(_c.body), .headers = tern_enc(_c.headers), .upgrade = 0 }}; }})'),
    'web._gzip': (['str'], 'str', 'web_gzip({0})'),
    'web._log': (['str'], 'void', 'web_log({0})'),
    'web._request_id': ([], 'str', 'web_request_id()'),
    'web._now_us': ([], 'int', 'web_now_us()'),
    'web.url_encode': (['str'], 'str', 'web_url_encode({0})'),
    'web.error': ([], 'str', 'web_error()'),
})
# Method names that mean something else on one receiver type: (receiver type, name) ->
# function. r.get(path, h) on a web.Router is web.route_get (web.get is the HTTP
# client); out.send(data) on a web.Stream is web.sse_send (web.send is a WebSocket's);
# req.json(&v) on a web.Request decodes its body (json.decode(req.body, &v)).
METHOD_ALIASES = {('web.Router', m): 'web.route_' + m for m in ('get', 'post', 'put', 'delete', 'patch')}
METHOD_ALIASES.update({('web.Stream', 'send'): 'web.sse_send', ('web.Request', 'json'): 'json.decode'})
from .stdlib_fns import STDLIB_FNS  # noqa: E402 (crypto, tls, ...: owned by the stdlib workstream)
STD_FNS.update(STDLIB_FNS)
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


def is_tuple(t):
    return t.startswith('(')


def tuple_elems(t):
    """'(int,[str])' -> ['int', '[str]']"""
    return split_top(t[1:-1])


def tuple_field(name):
    """`t.0` names the tuple's field `_0` (C field names can't start with a digit)."""
    return '_' + name if name.isdigit() else name


def is_heap(t):
    """Types stored as refcounted heap blocks (compressed references inside structs)."""
    return is_arr(t) or t == 'str' or is_map(t) or is_fn(t) or is_handle(t)


# Handles: chan[T], task[T], shared[T]. Copying one shares the same channel / task / cell
# (they're the one place values are shared, and all three are internally synchronized).
HANDLES = ('chan', 'task', 'shared')


def is_handle(t):
    return t.endswith(']') and t.split('[', 1)[0] in HANDLES


def handle_parts(t):
    """'chan[[int]]' -> ('chan', '[int]')"""
    k, rest = t.split('[', 1)
    return k, rest[:-1]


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
