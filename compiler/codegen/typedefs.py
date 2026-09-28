# Part of ternc, the Tern compiler. See compiler/__init__.py for the layout.
import os

from ..ast import N
from ..errors import CompileError
from ..types import *  # noqa: F401,F403
from .names import *  # noqa: F401,F403

class TypedefsMixin:
    """C type definitions: array, map, and struct layouts and their helper functions."""

    # ---- type definitions and helpers
    def gen_types(self):
        out = []
        for t in sorted(self.array_types) + sorted(self.map_types):
            out.append(f"typedef struct {mangle(t)}_t {mangle(t)}_t;")
        # structs in by-value dependency order
        done, order = set(), []

        def visit(n):
            if n in done:
                return
            done.add(n)
            for _, ft in self.fields_of(n):
                if ft in self.structs:
                    visit(ft)
            order.append(n)

        for n in self.structs:
            visit(n)
        for n in order:
            node = self.structs[n]
            if node.kind == 'enum':                  # a tagged union
                arms = []
                for v, fs in node.variants:
                    if fs:
                        inner = ' '.join(f"{self.stype('[' + ft + ']' if (v, f) in node.boxed else ft)} {cf(f)};" for f, ft in fs)
                        arms.append(f"struct {{ {inner} }} {cf(v)};")
                out.append(f"typedef struct {{ uint32_t tag; union {{ char _none; {' '.join(arms)} }} u; }} {mangle(n)}_t;")
                continue
            fields = ' '.join(f"{self.stype(ft)} {cf(fname)};" for fname, ft in self.structs[n].fields)
            out.append(f"typedef struct {{ {fields} }} {mangle(n)}_t;")
        for t in sorted(self.array_types):
            m = mangle(t)
            dt = 'uint64_t' if t == '[bool]' else self.stype(elem(t))   # [bool] packs 64 flags per word
            out.append(f"struct {m}_t {{ int32_t rc; uint32_t len; {dt} data[]; }};   // header: see tern_hdr")
        for t in sorted(self.map_types):
            m, (kt, vt) = mangle(t), map_kv(t)
            out.append(f"typedef struct {{ uint64_t h; {self.stype(kt)} key; {self.stype(vt)} val; }} {m}_e;")
            out.append(f"struct {m}_t {{ int32_t rc; uint32_t len; uint32_t cap; uint32_t used; {m}_e e[]; }};")
        # function types: the C signature of their code, and rc helpers shared by all of them
        for t in sorted(self.fn_types):
            m, (modes, types, ret) = mangle(t), fn_parts(t)
            params = ', '.join(['tern_fnv*'] + [self.ctype(x) + ('*' if md == 'inout' else '') for md, x in zip(modes, types)])
            out.append(f"typedef {'void' if ret == 'void' else self.ctype(ret)} (*{m}_code)({params});")
            out.append(f"static inline void rt_{m}(tern_fnv* v) {{ rt_fn(v); }} "
                       f"static inline void rl_{m}(tern_fnv* v) {{ rl_fn(v); }} "
                       f"static void pr_{m}(tern_fnv* v, bool nested) {{ pr_fn(v, nested); }}")
        # prototypes for rc helpers and printers
        all_types = set(self.array_types) | set(self.map_types) | set(self.structs) | PRIMS
        for t in sorted(all_types):
            m, ct = mangle(t), self.ctype(t)
            if self.is_rc(t):
                out.append(f"static inline void rt_{m}({ct} v); static inline void rl_{m}({ct} v);")
            out.append(f"static void pr_{m}({ct} v, bool nested);")
        for t in sorted(self.array_types):
            out.append(self.array_helpers(t))
        for t in sorted(self.map_types):
            out.append(self.map_helpers(t))
        for n in self.structs:
            m, ct = mangle(n), self.ctype(n)
            node = self.structs[n]
            if node.kind == 'enum':
                out.extend(self.enum_helpers(n))
                continue
            if self.is_rc(n):
                rcf = [(f, ft) for f, ft in self.structs[n].fields if self.is_rc(ft)]
                out.append(f"static inline void rt_{m}({ct} v) {{ " +
                           ' '.join(f"rt_{mangle(ft)}({self.dec('v.' + cf(f), ft)});" for f, ft in rcf) + " }")
                out.append(f"static inline void rl_{m}({ct} v) {{ " +
                           ' '.join(f"rl_{mangle(ft)}({self.dec('v.' + cf(f), ft)});" for f, ft in rcf) + " }")
            parts = [f'fputs("{n}{{", stdout);']
            for k, (f, ft) in enumerate(self.structs[n].fields):
                sep = ', ' if k else ''
                parts.append(f'fputs("{sep}{f}: ", stdout); pr_{mangle(ft)}({self.dec("v." + cf(f), ft)}, true);')
            parts.append('fputs("}", stdout);')
            out.append(f"static void pr_{m}({ct} v, bool nested) {{ (void)nested; {' '.join(parts)} }}")
        out.append('static void pr_i(int64_t v, bool nested) { (void)nested; printf("%lld", (long long)v); }')
        out.append('static void pr_f(double v, bool nested) { (void)nested; char b[40]; '
                   'for (int p = 15; p <= 17; p++) { snprintf(b, sizeof b, "%.*g", p, v); if (strtod(b, 0) == v) break; } '
                   'if (!strpbrk(b, ".eni")) strcat(b, ".0"); fputs(b, stdout); }')
        out.append('static void pr_b(bool v, bool nested) { (void)nested; fputs(v ? "true" : "false", stdout); }')
        out.append('static void pr_p(void* v, bool nested) { (void)nested; if (v) printf("ptr(%p)", v); else fputs("null", stdout); }')
        return '\n'.join(out)

    def enum_helpers(self, n):
        node = self.structs[n]
        m, ct = mangle(n), self.ctype(n)
        out = []
        cases_rt, cases_rl, cases_pr = [], [], []
        for i, (v, fs) in enumerate(node.variants):
            stored = [(f, '[' + ft + ']' if (v, f) in node.boxed else ft) for f, ft in fs]
            rc = [(f, st) for f, st in stored if self.is_rc(st)]
            if rc:
                cases_rt.append(f"case {i}: " + ' '.join(f"rt_{mangle(st)}({self.dec(f'v.u.{cf(v)}.{cf(f)}', st)});" for f, st in rc) + " break;")
                cases_rl.append(f"case {i}: " + ' '.join(f"rl_{mangle(st)}({self.dec(f'v.u.{cf(v)}.{cf(f)}', st)});" for f, st in rc) + " break;")
            shown = [f'fputs("{n}.{v}", stdout);']
            if fs:
                shown.append('putchar(\'(\');')
                for k, (f, ft) in enumerate(fs):
                    val = (self.dec(f"(({self.ctype('[' + ft + ']')})tern_dec(v.u.{cf(v)}.{cf(f)}))->data[0]", ft)
                           if (v, f) in node.boxed else self.dec(f"v.u.{cf(v)}.{cf(f)}", ft))
                    shown.append(f'fputs("{", " if k else ""}{f}: ", stdout); pr_{mangle(ft)}({val}, true);')
                shown.append('putchar(\')\');')
            cases_pr.append(f"case {i}: {' '.join(shown)} break;")
        if self.is_rc(n):
            out.append(f"static inline void rt_{m}({ct} v) {{ switch (v.tag) {{ {' '.join(cases_rt)} default: break; }} }}")
            out.append(f"static inline void rl_{m}({ct} v) {{ switch (v.tag) {{ {' '.join(cases_rl)} default: break; }} }}")
        out.append(f"static void pr_{m}({ct} v, bool nested) {{ (void)nested; switch (v.tag) {{ {' '.join(cases_pr)} }} }}")
        return out

    def bool_array_helpers(self):
        """[bool] is bit-packed. Safe because nothing can hold a reference to one element:
        Rust can't do this for Vec<bool> since `&mut bool` must point at a real byte."""
        return """
static inline size_t Ab_bytes(int64_t cap) { return sizeof(Ab_t) + (size_t)((cap + 63) / 64) * 8; }
static inline int64_t Ab_cap(Ab_t* a) {
    uint32_t c = tern_block_class(a);
    return c ? ((int64_t)c * 8 - (int64_t)sizeof(Ab_t)) / 8 * 64 : tern_block_big_cap(a);
}
static inline Ab_t* Ab_new(int64_t cap) {
    if (cap < 1) return (Ab_t*)tern_base;
    cap = (cap + 63) & ~(int64_t)63;
    return (Ab_t*)tern_block_new(Ab_bytes(cap), cap);
}
static inline void rt_Ab(Ab_t* a) { if (a && a->rc >= 0) tern_retain(&a->rc); }
static inline void rl_Ab(Ab_t* a) { if (a && tern_release(&a->rc)) tern_block_free(a); }
static Ab_t* Ab_copy(Ab_t* a) {
    Ab_t* b = Ab_new(a->len + 64); b->len = a->len;
    memcpy(b->data, a->data, (size_t)((a->len + 63) / 64) * 8);
    if (a->rc >= 0) TERN_COUNT(tern_n_cow);
    return b;
}
static inline Ab_t* Ab_unique(Ab_t** p) {
    Ab_t* a = *p;
    if (TERN_UNLIKELY(!tern_is_unique(&a->rc))) { Ab_t* b = Ab_copy(a); rl_Ab(a); *p = b; return b; }
    return a;
}
static inline Ab_t* Ab_unique_c(uint32_t* s) {
    Ab_t* a = (Ab_t*)tern_dec(*s);
    if (TERN_UNLIKELY(!tern_is_unique(&a->rc))) { Ab_t* b = Ab_copy(a); rl_Ab(a); *s = tern_enc(b); return b; }
    return a;
}
static inline bool Ab_bit(const Ab_t* a, int64_t i) { return (a->data[i >> 6] >> (i & 63)) & 1; }
static inline void Ab_put(Ab_t* a, int64_t i, bool v) {
    uint64_t m = (uint64_t)1 << (i & 63), *w = &a->data[i >> 6];
    *w = (*w & ~m) | (-(uint64_t)v & m);
}
static inline bool Ab_getn(const Ab_t* a, int64_t i, int64_t n, int line) {
    if (TERN_UNLIKELY((uint64_t)i >= (uint64_t)n)) tern_oob(i, n, line);
    return Ab_bit(a, i);
}
static inline bool Ab_get(const Ab_t* a, int64_t i, int line) { return Ab_getn(a, i, a->len, line); }
static inline void Ab_setn(Ab_t* a, int64_t i, int64_t n, bool v, int line) {
    if (TERN_UNLIKELY((uint64_t)i >= (uint64_t)n)) tern_oob(i, n, line);
    Ab_put(a, i, v);
}
static inline void Ab_set(Ab_t* a, int64_t i, bool v, int line) { Ab_setn(a, i, a->len, v, line); }
static inline bool Ab_pop(Ab_t** p, int line) {
    Ab_t* a = Ab_unique(p);
    if (TERN_UNLIKELY(a->len == 0)) tern_panic(line, "pop() from an empty array");
    a->len--;
    return Ab_bit(a, a->len);
}
static void Ab_push(Ab_t** p, bool v) {
    Ab_t* a = Ab_unique(p);
    if (TERN_UNLIKELY(a->len == Ab_cap(a))) {
        if (TERN_UNLIKELY(a->len >= UINT32_MAX - 64)) tern_panic(0, "array too large (over 4 billion elements)");
        Ab_t* b = Ab_new(Ab_cap(a) * 2);
        memcpy(b->data, a->data, (size_t)((a->len + 63) / 64) * 8);
        b->len = a->len;
        tern_block_free(a);
        *p = a = b;
    }
    Ab_put(a, a->len++, v);
}
static Ab_t* Ab_fill(int64_t n, bool v) {
    if (n < 0) tern_panic(0, "negative array length");
    if (n == 0) return (Ab_t*)tern_base;
    if (!v) {   // fresh region memory is already zero
        int64_t cap = (n + 63) & ~(int64_t)63;
        Ab_t* z = (Ab_t*)tern_block_new_z(Ab_bytes(cap), cap, true); z->len = (uint32_t)n; return z;
    }
    Ab_t* a = Ab_new(n); a->len = (uint32_t)n;
    memset(a->data, 0xff, (size_t)((n + 63) / 64) * 8);
    return a;
}
static bool Ab_contains(Ab_t* a, bool x) { for (int64_t i = 0; i < a->len; i++) if (Ab_bit(a, i) == x) return true; return false; }
static Ab_t* Ab_slice(Ab_t* a, int64_t lo, int64_t hi, int line) {
    tern_range(&lo, &hi, a->len, line);
    Ab_t* b = Ab_new(hi - lo);
    for (int64_t i = lo; i < hi; i++) Ab_put(b, i - lo, Ab_bit(a, i));
    if (hi > lo) b->len = (uint32_t)(hi - lo);
    return b;
}
static void pr_Ab(Ab_t* a, bool nested) {
    (void)nested; putchar('[');
    for (int64_t i = 0; i < a->len; i++) { if (i) fputs(", ", stdout); fputs(Ab_bit(a, i) ? "true" : "false", stdout); }
    putchar(']');
}"""

    def map_helpers(self, t):
        """An insertion-ordered hash map: entries in insertion order (deleted ones have h = 0)
        followed by a power-of-two index of entry numbers (0 = empty slot)."""
        m, (kt, vt) = mangle(t), map_kv(t)
        ct, kv, vv = self.ctype(t), self.ctype(kt), self.ctype(vt)
        hash_ = 'str_hash(k)' if kt == 'str' else '(uint64_t)k * 0x9E3779B97F4A7C15ull ^ ((uint64_t)k >> 29)'
        keq = 'str_eq((Str_t*)tern_dec(e->key), k)' if kt == 'str' else 'e->key == k'
        rel = ' '.join(f"rl_{mangle(x)}({self.dec('e->' + f, x)});" for f, x in (('key', kt), ('val', vt)) if self.is_rc(x))
        ret = ' '.join(f"rt_{mangle(x)}({self.dec('e->' + f, x)});" for f, x in (('key', kt), ('val', vt)) if self.is_rc(x))
        rel_val = f"rl_{mangle(vt)}({self.dec('e->val', vt)});" if self.is_rc(vt) else ''
        rel_k = f"rl_{mangle(kt)}(k);" if self.is_rc(kt) else ''
        ak, av = mangle('[' + kt + ']'), mangle('[' + vt + ']')
        keys_fn = f"""static {ak}_t* {m}_keys({ct} m) {{
    {ak}_t* a = {ak}_new(m->len);
    for (uint32_t i = 0; i < m->used; i++) {{ {m}_e* e = &m->e[i]; if (!e->h) continue;
        {f'rt_{mangle(kt)}({self.dec("e->key", kt)});' if self.is_rc(kt) else ''} a->data[a->len++] = e->key; }}
    return a;
}}""" if '[' + kt + ']' in self.array_types else ''
        values_fn = f"""static {av}_t* {m}_values({ct} m) {{
    {av}_t* a = {av}_new(m->len);
    for (uint32_t i = 0; i < m->used; i++) {{ {m}_e* e = &m->e[i]; if (!e->h) continue;
        {f'rt_{mangle(vt)}({self.dec("e->val", vt)});' if self.is_rc(vt) else ''} a->data[a->len++] = e->val; }}
    return a;
}}""" if '[' + vt + ']' in self.array_types and vt != 'bool' else ''
        return f"""
static inline uint32_t* {m}_idx({ct} m) {{ return (uint32_t*)&m->e[m->cap]; }}
static inline size_t {m}_bytes(uint32_t cap) {{ return sizeof({m}_t) + cap * sizeof({m}_e) + 2 * (size_t)cap * 4; }}
static inline uint64_t {m}_hash({kv} k) {{ uint64_t h = {hash_}; h ^= h >> 32; return h | 1; }}
static {ct} {m}_new(uint32_t cap) {{
    uint32_t c = 8;
    while (c < cap) c *= 2;
    {ct} m = ({ct})tern_block_new({m}_bytes(c), c);
    m->cap = c; m->used = 0;
    memset({m}_idx(m), 0, 2 * (size_t)c * 4);
    return m;
}}
static inline void rt_{m}({ct} m) {{ if (m && m->rc >= 0) tern_retain(&m->rc); }}
__attribute__((noinline)) static void rl_{m}_dead({ct} m) {{
    for (uint32_t i = 0; i < m->used; i++) {{ {m}_e* e = &m->e[i]; if (e->h) {{ {rel} }} }}
    tern_block_free(m);
}}
static inline void rl_{m}({ct} m) {{ if (m && tern_release(&m->rc)) rl_{m}_dead(m); }}
static inline int64_t {m}_find({ct} m, {kv} k, uint64_t h) {{
    if (m->cap == 0) return -1;
    uint32_t mask = 2 * m->cap - 1, *ix = {m}_idx(m);
    for (uint32_t i = (uint32_t)h & mask;; i = (i + 1) & mask) {{
        uint32_t s = ix[i];
        if (!s) return -1;
        {m}_e* e = &m->e[s - 1];
        if (e->h == h && {keq}) return s - 1;
    }}
}}
static inline void {m}_link({ct} m, uint64_t h, uint32_t n) {{
    uint32_t mask = 2 * m->cap - 1, *ix = {m}_idx(m);
    uint32_t i = (uint32_t)h & mask;
    while (ix[i]) i = (i + 1) & mask;
    ix[i] = n + 1;
}}
// move the live entries into a fresh table (dropping deleted ones), freeing the old block
static {ct} {m}_rebuild({ct} m, uint32_t cap) {{
    {ct} n = {m}_new(cap);
    for (uint32_t i = 0; i < m->used; i++) {{
        {m}_e* e = &m->e[i];
        if (!e->h) continue;
        n->e[n->used] = *e; {m}_link(n, e->h, n->used); n->used++;
    }}
    n->len = n->used;
    if ((char*)m != tern_base) tern_block_free(m);
    return n;
}}
static {ct} {m}_copy({ct} m) {{
    {ct} n = {m}_new(m->len + 1);
    for (uint32_t i = 0; i < m->used; i++) {{
        {m}_e* e = &m->e[i];
        if (!e->h) continue;
        {ret}
        n->e[n->used] = *e; {m}_link(n, e->h, n->used); n->used++;
    }}
    n->len = n->used;
    if (m->rc >= 0) TERN_COUNT(tern_n_cow);
    return n;
}}
static inline {ct} {m}_unique({ct}* p) {{
    {ct} m = *p;
    if (TERN_UNLIKELY(!tern_is_unique(&m->rc))) {{ {ct} n = {m}_copy(m); rl_{m}(m); *p = n; return n; }}
    return m;
}}
static inline {ct} {m}_unique_c(uint32_t* s) {{
    {ct} m = ({ct})tern_dec(*s);
    if (TERN_UNLIKELY(!tern_is_unique(&m->rc))) {{ {ct} n = {m}_copy(m); rl_{m}(m); *s = tern_enc(n); return n; }}
    return m;
}}
static {self.stype(vt)}* {m}_at({ct} m, {kv} k, int line) {{
    int64_t i = {m}_find(m, k, {m}_hash(k));
    if (TERN_UNLIKELY(i < 0)) tern_panic(line, "key not found (use m.get(key, default) or `key in m`)");
    return &m->e[i].val;
}}
static inline {vv} {m}_get({ct} m, {kv} k, {vv} d) {{
    int64_t i = {m}_find(m, k, {m}_hash(k));
    return i < 0 ? d : {self.dec('m->e[i].val', vt)};
}}
static inline bool {m}_contains({ct} m, {kv} k) {{ return {m}_find(m, k, {m}_hash(k)) >= 0; }}
// insert or replace; takes ownership of k and v
static void {m}_put({ct}* p, {kv} k, {vv} v) {{
    {ct} m = {m}_unique(p);
    uint64_t h = {m}_hash(k);
    int64_t i = {m}_find(m, k, h);
    if (i >= 0) {{ {m}_e* e = &m->e[i]; {rel_val} e->val = {self.enc('v', vt)}; {rel_k} return; }}
    if (m->used == m->cap) {{ *p = m = {m}_rebuild(m, m->len + 1 > m->cap / 2 ? m->cap * 2 : m->cap); }}
    {m}_e* e = &m->e[m->used];
    e->h = h; e->key = {self.enc('k', kt)}; e->val = {self.enc('v', vt)};
    {m}_link(m, h, m->used);
    m->used++; m->len++;
}}
static void {m}_remove({ct}* p, {kv} k) {{
    {ct} m = {m}_unique(p);
    int64_t i = {m}_find(m, k, {m}_hash(k));
    if (i < 0) return;
    {m}_e* e = &m->e[i];
    {rel}
    memset(e, 0, sizeof *e);     // h = 0: deleted (its index slot keeps probe chains intact)
    m->len--;
}}
static {self.stype(vt)}* {m}_slotw({ct} m, {kv} k, int line) {{ return {m}_at(m, k, line); }}
{keys_fn}
{values_fn}
static void pr_{m}({ct} m, bool nested) {{
    (void)nested; putchar('{{'); bool first = true;
    for (uint32_t i = 0; i < m->used; i++) {{
        {m}_e* e = &m->e[i]; if (!e->h) continue;
        if (!first) fputs(", ", stdout); first = false;
        pr_{mangle(kt)}({self.dec('e->key', kt)}, true); fputs(": ", stdout); pr_{mangle(vt)}({self.dec('e->val', vt)}, true);
    }}
    putchar('}}');
}}"""

    def unique_c(self, m, ct, copy, rl):
        """Make an array stored as a compressed reference unique, updating the slot."""
        return f"""static inline {ct} {m}_unique_c(uint32_t* s) {{
    {ct} a = ({ct})tern_dec(*s);
    if (TERN_UNLIKELY(!tern_is_unique(&a->rc))) {{ {ct} b = {copy}(a); {rl}(a); *s = tern_enc(b); return b; }}
    return a;
}}"""

    def array_helpers(self, t):
        if t == '[bool]':
            return self.bool_array_helpers()
        m, et = mangle(t), elem(t)
        ct, ec, ev = self.ctype(t), self.stype(et), self.ctype(et)   # ec: stored element, ev: element value
        erc = self.is_rc(et)
        em = mangle(et)
        # children are released last-to-first so the free lists hand blocks back in the same
        # order the next structure allocates them: rebuilt data lands in the old layout
        rel_elems = f"for (int64_t i = (int64_t)a->len - 1; i >= 0; i--) rl_{em}({self.dec('a->data[i]', et)});" if erc else ""
        ret_elems = f"for (int64_t i = 0; i < b->len; i++) rt_{em}({self.dec('b->data[i]', et)});" if erc else ""
        store_v = self.enc('v', et)
        eq = {'int': 'a->data[i] == x', 'float': 'a->data[i] == x', 'bool': 'a->data[i] == x', 'ptr': 'a->data[i] == x',
              'str': 'str_eq((Str_t*)tern_dec(a->data[i]), x)'}.get(et)
        contains = (f"static bool {m}_contains({ct} a, {ev} x) {{ "
                    f"for (uint32_t i = 0; i < a->len; i++) if ({eq}) return true; return false; }}") if eq else ""
        # filling with zero bits (0, 0.0, false, or []): fresh region memory is already zero
        zero_test = {'int': 'v == 0', 'float': 'v == 0.0 && !signbit(v)', 'bool': '!v', 'ptr': '!v'}.get(et)
        if is_heap(et):
            zero_test = '(char*)v == tern_base'
        zero_fast = (f"if ({zero_test}) {{ {ct} z = ({ct})tern_block_new_z({m}_bytes(n), n, true); "
                     f"z->len = (uint32_t)n; return z; }}") if zero_test else ""
        uc = self.unique_c(m, ct, f"{m}_copy", f"rl_{m}")
        return f"""
static inline size_t {m}_bytes(int64_t cap) {{ return sizeof({m}_t) + (size_t)cap * sizeof({ec}); }}
static inline int64_t {m}_cap({ct} a) {{
    uint32_t c = tern_block_class(a);
    return c ? ((int64_t)c * 8 - (int64_t)sizeof({m}_t)) / (int64_t)sizeof({ec}) : tern_block_big_cap(a);
}}
static inline {ct} {m}_new(int64_t cap) {{
    if (cap < 1) return ({ct})tern_base;   // the shared empty array: `[]` costs no allocation
    return ({ct})tern_block_new({m}_bytes(cap), cap);
}}
static inline void rt_{m}({ct} a) {{ if (a && a->rc >= 0) tern_retain(&a->rc); }}
// release: the common cases (empty, shared) are inline; only a dying array takes a call
__attribute__((noinline)) static void rl_{m}_dead({ct} a) {{
    {rel_elems} tern_block_free(a);
}}
static inline void rl_{m}({ct} a) {{
    if (a && tern_release(&a->rc)) rl_{m}_dead(a);
}}
static {ct} {m}_copy({ct} a) {{
    {ct} b = {m}_new(a->len + (a->len >> 3) + 4); b->len = a->len;
    memcpy(b->data, a->data, (size_t)a->len * sizeof({ec}));
    {ret_elems}
    if (a->rc >= 0) TERN_COUNT(tern_n_cow);   // growing the shared empty array isn't a copy
    return b;
}}
static inline {ct} {m}_unique({ct}* p) {{
    {ct} a = *p;
    if (TERN_UNLIKELY(!tern_is_unique(&a->rc))) {{ {ct} b = {m}_copy(a); rl_{m}(a); *p = b; return b; }}
    return a;
}}
{uc}
static inline {ec}* {m}_at({ct} a, int64_t i, int line) {{
    if (TERN_UNLIKELY((uint64_t)i >= (uint64_t)a->len)) tern_oob(i, a->len, line);
    return &a->data[i];
}}
static inline {ec}* {m}_atn({ct} a, int64_t i, int64_t n, int line) {{
    if (TERN_UNLIKELY((uint64_t)i >= (uint64_t)n)) tern_oob(i, n, line);
    return &a->data[i];
}}
__attribute__((noinline)) static {ct} {m}_grow({ct} a) {{
    if (TERN_UNLIKELY(a->len == UINT32_MAX)) tern_panic(0, "array too large (over 4 billion elements)");
    int64_t nc = {m}_cap(a) * 2;
    if (nc < 4) nc = 4;
    if (nc > (int64_t)UINT32_MAX) nc = UINT32_MAX;
    if (tern_block_extend(a, {m}_bytes(nc), nc)) return a;
    {ct} b = {m}_new(nc);
    memcpy(b->data, a->data, (size_t)a->len * sizeof({ec}));   // elements move, no refcount change
    b->len = a->len;
    tern_block_free(a);
    return b;
}}
// removes and returns the last element (ownership moves to the caller)
static inline {ev} {m}_pop({ct}* p, int line) {{
    {ct} a = {m}_unique(p);
    if (TERN_UNLIKELY(a->len == 0)) tern_panic(line, "pop() from an empty array");
    a->len--;
    return {self.dec('a->data[a->len]', et)};
}}
static inline void {m}_push({ct}* p, {ev} v) {{
    {ct} a = {m}_unique(p);
    if (TERN_UNLIKELY(a->len == {m}_cap(a))) *p = a = {m}_grow(a);
    a->data[a->len++] = {store_v};
}}
static {ct} {m}_fill(int64_t n, {ev} v) {{
    if (n < 0) tern_panic(0, "negative array length");
    if (n == 0) return ({ct})tern_base;
    {zero_fast}
    {ct} a = {m}_new(n); a->len = (uint32_t)n;
    for (int64_t i = 0; i < n; i++) {{ a->data[i] = {store_v}; {f'rt_{em}(v);' if erc else ''} }}
    return a;
}}
static {ct} {m}_slice({ct} a, int64_t lo, int64_t hi, int line) {{
    tern_range(&lo, &hi, a->len, line);
    {ct} b = {m}_new(hi - lo);
    if (hi == lo) return b;
    memcpy(b->data, a->data + lo, (size_t)(hi - lo) * sizeof({ec}));
    b->len = (uint32_t)(hi - lo);
    {ret_elems}
    return b;
}}
{contains}
static void pr_{m}({ct} a, bool nested) {{
    (void)nested; putchar('[');
    for (int64_t i = 0; i < a->len; i++) {{ if (i) fputs(", ", stdout); pr_{em}({self.dec('a->data[i]', et)}, true); }}
    putchar(']');
}}"""
