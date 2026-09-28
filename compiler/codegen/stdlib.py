# Part of ternc, the Tern compiler. See compiler/__init__.py for the layout.
import os

from ..ast import N
from ..errors import CompileError
from ..types import *  # noqa: F401,F403
from .names import *  # noqa: F401,F403

class StdlibMixin:
    """Generated glue for the standard library: JSON codecs, SQLite rows, and the HTTP server."""

    # ---- JSON: one encoder and one decoder per type, generated on demand
    def need_json(self, t, into):
        if t in into:
            return
        into.add(t)
        if is_arr(t):
            self.need_json(elem(t), into)
        elif is_map(t):
            self.need_json(map_kv(t)[1], into)
        elif t in self.structs:
            for _, ft in self.structs[t].fields:
                self.need_json(ft, into)

    def zero(self, t):
        if is_heap(t):
            return f"(({self.ctype(t)})tern_base)"
        if t in self.structs:
            return f"(({self.ctype(t)}){{0}})"
        return {'int': '0', 'float': '0.0', 'bool': 'false', 'ptr': 'NULL'}[t]

    def gen_json(self):
        protos, defs = [], []
        for t in sorted(self.json_enc):
            m, ct = mangle(t), self.ctype(t)
            protos.append(f"static void je_{m}(Str_t** o, {ct} v);")
            if t == 'int':
                body = "str_append_int(o, v);"
            elif t == 'float':
                body = "str_append_json_float(o, v);"
            elif t == 'bool':
                body = "str_append_bool(o, v);"
            elif t == 'str':
                body = "str_append_json(o, v);"
            elif t == '[bool]':
                body = ('str_append_raw(o, "[", 1); for (int64_t i = 0; i < v->len; i++) { if (i) str_append_raw(o, ",", 1); '
                        'str_append_bool(o, Ab_bit(v, i)); } str_append_raw(o, "]", 1);')
            elif is_arr(t):
                et = elem(t)
                body = (f'str_append_raw(o, "[", 1); for (uint32_t i = 0; i < v->len; i++) {{ if (i) str_append_raw(o, ",", 1); '
                        f'je_{mangle(et)}(o, {self.dec("v->data[i]", et)}); }} str_append_raw(o, "]", 1);')
            elif is_map(t):
                kt, vt = map_kv(t)
                key = ("str_append_json(o, (Str_t*)tern_dec(e->key));" if kt == 'str' else
                       'str_append_raw(o, "\\"", 1); str_append_int(o, e->key); str_append_raw(o, "\\"", 1);')
                body = (f'str_append_raw(o, "{{", 1); bool first = true; for (uint32_t i = 0; i < v->used; i++) {{ '
                        f'{m}_e* e = &v->e[i]; if (!e->h) continue; if (!first) str_append_raw(o, ",", 1); first = false; '
                        f'{key} str_append_raw(o, ":", 1); je_{mangle(vt)}(o, {self.dec("e->val", vt)}); }} '
                        f'str_append_raw(o, "}}", 1);')
            else:
                parts = ['str_append_raw(o, "{", 1);']
                for i, (f, ft) in enumerate(self.structs[t].fields):
                    lit, n = c_bytes(('' if i == 0 else ',') + '"' + f + '":')
                    parts.append(f'str_append_raw(o, {lit}, {n}); je_{mangle(ft)}(o, {self.dec("v." + cf(f), ft)});')
                parts.append('str_append_raw(o, "}", 1);')
                body = ' '.join(parts)
            defs.append(f"static void je_{m}(Str_t** o, {ct} v) {{ {body} }}")
        for t in sorted(self.json_dec):
            m, ct = mangle(t), self.ctype(t)
            protos.append(f"static bool jd_{m}(tern_jp* j, {ct}* out);")
            if t == 'int':
                body = "return jp_int(j, out);"
            elif t == 'float':
                body = "return jp_float(j, out);"
            elif t == 'bool':
                body = "return jp_bool(j, out);"
            elif t == 'str':
                body = "Str_t* s; if (!jp_str(j, &s)) return false; rl_s(*out); *out = s; return true;"
            elif is_arr(t):
                et = elem(t)
                em = mangle(et)
                drop = f"rl_{em}(e);" if self.is_rc(et) else ""
                body = (f"if (!jp_eat(j, '[')) return false; {ct} a = {m}_new(0); "
                        f"if (!jp_eat(j, ']')) {{ do {{ {self.ctype(et)} e = {self.zero(et)}; "
                        f"if (!jd_{em}(j, &e)) {{ {drop} rl_{m}(a); return false; }} {m}_push(&a, e); }} while (jp_eat(j, ',')); "
                        f"if (!jp_eat(j, ']')) {{ rl_{m}(a); return false; }} }} rl_{m}(*out); *out = a; return true;")
            elif is_map(t):
                kt, vt = map_kv(t)
                vm = mangle(vt)
                drop = f"rl_{vm}(v);" if self.is_rc(vt) else ""
                if kt == 'str':
                    key = "Str_t* key = k;"
                    drop_k = "rl_s(k);"
                else:
                    key = ("int64_t key = str_to_int(k, INT64_MIN); rl_s(k); "
                           "if (key == INT64_MIN) { rl_" + m + "(mp); return false; }")
                    drop_k = ""
                body = (f"if (!jp_eat(j, '{{')) return false; {ct} mp = {m}_new(0); "
                        f"if (!jp_eat(j, '}}')) {{ do {{ Str_t* k; if (!jp_str(j, &k)) {{ rl_{m}(mp); return false; }} "
                        f"if (!jp_eat(j, ':')) {{ rl_s(k); rl_{m}(mp); return false; }} "
                        f"{self.ctype(vt)} v = {self.zero(vt)}; if (!jd_{vm}(j, &v)) {{ {drop} rl_s(k); rl_{m}(mp); return false; }} "
                        f"{key} {m}_put(&mp, key, v); }} while (jp_eat(j, ',')); "
                        f"if (!jp_eat(j, '}}')) {{ rl_{m}(mp); return false; }} }} rl_{m}(*out); *out = mp; return true;")
                _ = drop_k
            else:
                arms = []
                for f, ft in self.structs[t].fields:
                    lit, n = c_bytes(f)
                    fm = mangle(ft)
                    if is_heap(ft):
                        target = (f"{{ {self.ctype(ft)} cur = {self.dec('out->' + cf(f), ft)}; ok = jd_{fm}(j, &cur); "
                                  f"out->{cf(f)} = tern_enc(cur); }}")
                    else:
                        target = f"ok = jd_{fm}(j, &out->{cf(f)});"
                    arms.append(f"else if (str_eq_lit(k, {lit}, {n})) {target}")
                body = ("if (!jp_eat(j, '{')) return false; if (jp_eat(j, '}')) return true; "
                        "do { Str_t* k; if (!jp_str(j, &k)) return false; if (!jp_eat(j, ':')) { rl_s(k); return false; } "
                        "bool ok; if (jp_null(j)) ok = true; " + ' '.join(arms) + " else ok = jp_skip(j); "
                        "rl_s(k); if (!ok) return false; } while (jp_eat(j, ',')); return jp_eat(j, '}');")
            defs.append(f"static bool jd_{m}(tern_jp* j, {ct}* out) {{ {body} }}")
        return protos + defs

    def db_query_glue(self):
        """db.query returns [{str: str}]: one map per row, column name -> text."""
        am, mm = mangle('[{str:str}]'), mangle('{str:str}')
        return f"""static {am}_t* tern_db_query(int64_t h, const Str_t* sql, const StrArr_t* params) {{
    sqlite3_stmt* st = tern_db_prepare(h, sql, params);
    {am}_t* rows = {am}_new(0);
    int rc, ncol = sqlite3_column_count(st);
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {{
        {mm}_t* row = {mm}_new((uint32_t)ncol);
        for (int i = 0; i < ncol; i++) {{
            const char* name = sqlite3_column_name(st, i);
            const unsigned char* v = sqlite3_column_text(st, i);
            {mm}_put(&row, str_from(name, (int64_t)strlen(name)),
                     v ? str_from((const char*)v, sqlite3_column_bytes(st, i)) : TERN_EMPTY_STR);
        }}
        {am}_push(&rows, row);
    }}
    if (rc != SQLITE_DONE) {{ rl_{am}(rows); tern_db_error(h, st); }}
    tern_db_done(st);
    return rows;
}}"""

    def db_rows_glue(self, t):
        """db.query_into: read rows straight into structs (columns matched to fields by name)."""
        row = elem(t) if is_arr(t) else t
        fields = self.structs[row].fields
        sm, ct = mangle(row), self.ctype(row)
        match = ' '.join(f'if (!strcmp(nm, "{f}")) col[{i}] = c;' for i, (f, _) in enumerate(fields))
        reads = []
        for i, (f, ft) in enumerate(fields):
            get = {'int': f'sqlite3_column_int64(st, col[{i}])', 'float': f'sqlite3_column_double(st, col[{i}])',
                   'bool': f'sqlite3_column_int64(st, col[{i}]) != 0',
                   'str': f'tern_enc(str_from((const char*)sqlite3_column_text(st, col[{i}]), sqlite3_column_bytes(st, col[{i}])))'}[ft]
            reads.append(f"if (col[{i}] >= 0) v.{cf(f)} = {get};")
        # filling an existing struct: a replaced string field releases its old value
        single = [r.replace("v.", "{ rl_s((Str_t*)tern_dec(v." + cf(f) + ")); v.", 1) + " }" if ft == 'str' else r
                  for r, (f, ft) in zip(reads, fields)]
        head = f"""static int64_t tern_dbq_{mangle(t)}(int64_t h, const Str_t* sql, const StrArr_t* params, {self.ctype(t)}* out) {{
    sqlite3_stmt* st = tern_db_prepare(h, sql, params);
    int col[{max(1, len(fields))}], ncol = sqlite3_column_count(st);
    for (int i = 0; i < {len(fields)}; i++) col[i] = -1;
    for (int c = 0; c < ncol; c++) {{ const char* nm = sqlite3_column_name(st, c); {match} }}
    int rc; int64_t n = 0;"""
        if is_arr(t):
            am = mangle(t)
            body = f"""
    {am}_t* a = {am}_new(0);
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {{ {ct} v = {{0}}; {' '.join(reads)} {am}_push(&a, v); n++; }}
    if (rc != SQLITE_DONE) {{ rl_{am}(a); tern_db_error(h, st); }}
    tern_db_done(st);
    rl_{am}(*out); *out = a;
    return n;
}}"""
        else:
            rel = f"rl_{sm}(*out);" if self.is_rc(row) else ""
            body = f"""
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {{
        if (n++ == 0) {{ {ct} v = *out; {f'rt_{sm}(v);' if self.is_rc(row) else ''} {' '.join(single)} {rel} *out = v; }}
    }}
    if (rc != SQLITE_DONE) tern_db_error(h, st);
    tern_db_done(st);
    return n;
}}"""
        return head + body

    def gen_serve(self, e, cx):
        self.uses_http = True
        """Generate the glue between the C HTTP server and the Tern handler, then serve forever."""
        n = self.tmp('')
        glue, h = f"tern_glue{n}", e.handler
        rq, rs, hm = self.ctype('http.Request'), self.ctype('http.Response'), '{str:str}'
        m = mangle(hm)
        state_decl, state_arg, lock, unlock = [], '', '', ''
        if len(e.args) == 3:
            p = h.params[1]
            ct = self.ctype(p.pty)
            if p.mode == 'inout':        # mutable app state: one request at a time
                state_decl = [f"static {ct}* tern_state{n};", f"static pthread_mutex_t tern_state_mu{n} = PTHREAD_MUTEX_INITIALIZER;"]
                cx.pre.append(f"tern_state{n} = &{self.place_lv(e.args[2].place, cx)};")
                state_arg = f", tern_state{n}"
                lock, unlock = f"pthread_mutex_lock(&tern_state_mu{n});", f"pthread_mutex_unlock(&tern_state_mu{n});"
            else:                        # read-only app state: shared by every thread, borrowed
                state_decl = [f"static {ct} tern_state{n};"]
                cx.pre.append(f"tern_state{n} = {self.own(cx, *self.expr(e.args[2], cx), p.pty)};")
                state_arg = f", tern_state{n}"
        suffix = ''
        if h.name in self.u_variant and len(h.params) == 2 and h.params[1].mode == 'inout' and \
                self.noesc.get((h.name, h.params[1].name)):
            suffix = ''                  # the caller's state may be shared, so use the checked version
        self.task_protos.extend(state_decl)
        self.task_protos.append(f"static void {glue}(tern_http_req* r, tern_conn* c);")
        self.task_defs.append(f"""static void {glue}(tern_http_req* r, tern_conn* c) {{
    {m}_t* hd = {m}_new((uint32_t)r->nh);
    for (int i = 0; i < r->nh; i++)
        {m}_put(&hd, str_from(r->hname[i].p, r->hname[i].n), str_from(r->hval[i].p, r->hval[i].n));
    {rq} req = {{ .method = tern_enc(str_from(r->method.p, r->method.n)), .path = tern_enc(str_from(r->path.p, r->path.n)),
        .query = tern_enc(str_from(r->query.p, r->query.n)), .headers = tern_enc(hd),
        .body = tern_enc(str_from(r->body.p, r->body.n)) }};
    // a runtime error in the handler unwinds here: answer 500 and keep serving
    jmp_buf jb;
    volatile int locked = 0;
    {rs} res;
    tern_catch = &jb;
    tern_in_request = true;
    if (_setjmp(jb)) {{
        tern_catch = NULL;
        tern_db_end_request();
        {'if (locked) ' + unlock if unlock else ''}
        fprintf(stderr, "tern: %.*s %.*s failed: %s\\n", (int)r->method.n, r->method.p, (int)r->path.n, r->path.p, tern_panic_msg);
        tern_http_begin(c, 500);
        tern_http_header(c, "Content-Type", 12, "text/plain; charset=utf-8", 25);
        Str_t* msg = str_from("internal server error", 21);
        tern_http_end(c, msg, r->close);
        rl_s(msg);
        rl_{mangle('http.Request')}(req);
        return;
    }}
    {lock + ' locked = 1;' if lock else ''}
    res = {cfn(h.name)}{suffix}(req{state_arg});
    {unlock + ' locked = 0;' if unlock else ''}
    tern_catch = NULL;
    tern_db_end_request();
    tern_http_begin(c, res.status);
    Str_t* ct = (Str_t*)tern_dec(res.content_type);
    if (ct->len) tern_http_header(c, "Content-Type", 12, ct->data, ct->len);
    {m}_t* rh = ({m}_t*)tern_dec(res.headers);
    for (uint32_t i = 0; i < rh->used; i++) {{
        if (!rh->e[i].h) continue;
        Str_t* k = (Str_t*)tern_dec(rh->e[i].key); Str_t* v = (Str_t*)tern_dec(rh->e[i].val);
        tern_http_header(c, k->data, k->len, v->data, v->len);
    }}
    tern_http_end(c, (Str_t*)tern_dec(res.body), r->close);
    rl_{mangle('http.Request')}(req);
    rl_{mangle('http.Response')}(res);
}}
""")
        port = self.expr(e.args[0], cx)[0]
        cx.pre.append(f"tern_serve({port}, {glue});")
        return '((void)0)', False
