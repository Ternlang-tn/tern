// Tern runtime: the html module (TERN_STD_HTML): HTML escaping and templates that escape by
// default. A template renders a JSON value (json.encode of any struct, map or array), so
// every Tern type can feed one. Syntax:
//   {{name}} {{user.name}} {{.}}      a value, HTML-escaped (null prints nothing)
//   {{{name}}}                        a value as is (trusted HTML only)
//   {{json name}}                     a value as JSON, safe inside <script> (< > & as \u escapes)
//   {{#each items}}...{{/each}}       once per array element (or object value); inside,
//                                     {{.}} is the element and {{@index}} its position
//   {{#if x}}...{{else}}...{{/if}}    x is true unless false, null, 0, "", [] or {}
//   {{#unless x}}...{{/unless}}
//   {{> other.html}}                  another template file (render_file only; relative to this one)
//   {{! a comment }}
// Names are looked up in the innermost {{#each}} element first, then outward.

TERN_TLS(char tern_html_err[256];)
static Str_t *tern_html_error(void) { return str_from(tern_html_err, (int64_t)strlen(tern_html_err)); }

// ---- escaping
static void tern_html_esc(Str_t **o, const char *p, size_t n) {
    const char *run = p, *e = p + n;
    for (; p < e; p++) {
        const char *rep;
        switch (*p) {
        case '&': rep = "&amp;"; break;
        case '<': rep = "&lt;"; break;
        case '>': rep = "&gt;"; break;
        case '"': rep = "&quot;"; break;
        case '\'': rep = "&#39;"; break;
        default: continue;
        }
        str_append_raw(o, run, p - run);
        str_append_raw(o, rep, (int64_t)strlen(rep));
        run = p + 1;
    }
    str_append_raw(o, run, e - run);
}
static Str_t *tern_html_escape(const Str_t *s) {
    Str_t *o = TERN_EMPTY_STR;
    tern_html_esc(&o, s->data, s->len);
    return o;
}

// ---- a small JSON tree (the render's data), allocated in one arena per render
enum { TH_NULL, TH_FALSE, TH_TRUE, TH_NUM, TH_STR, TH_ARR, TH_OBJ };
typedef struct th_val {
    int type;
    const char *s; uint32_t n;            // number text, or a string (decoded into the arena)
    struct th_val **kids;                 // array elements / object values
    const char **keys; uint32_t *klen;    // object keys
    uint32_t count;
    const char *raw; uint32_t rawn;       // its JSON text, for {{json}}
} th_val;
typedef struct { char *buf; size_t len, cap; struct th_blk *blocks; } th_arena;
typedef struct th_blk { struct th_blk *next; char data[]; } th_blk;
static void *th_alloc(th_arena *a, size_t n) {
    n = (n + 15) & ~(size_t)15;
    if (!a->buf || a->len + n > a->cap) {
        size_t cap = n > 65536 ? n : 65536;
        th_blk *b = (th_blk *)malloc(sizeof(th_blk) + cap);
        if (!b) tern_oom();
        b->next = a->blocks; a->blocks = b;
        a->buf = b->data; a->len = 0; a->cap = cap;
    }
    void *p = a->buf + a->len;
    a->len += n;
    return p;
}
static void th_free(th_arena *a) { for (th_blk *b = a->blocks, *nx; b; b = nx) { nx = b->next; free(b); } }
typedef struct { const char *p, *e; th_arena *a; int depth; } th_jp;
static int th_hexval(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }
static void th_ws(th_jp *j) { while (j->p < j->e && (*j->p == ' ' || *j->p == '\n' || *j->p == '\r' || *j->p == '\t')) j->p++; }
static bool th_str(th_jp *j, const char **out, uint32_t *n) {        // at the opening quote
    j->p++;
    const char *start = j->p;
    bool plain = true;
    while (j->p < j->e && *j->p != '"') { if (*j->p == '\\') { plain = false; j->p++; } j->p++; }
    if (j->p >= j->e) return false;
    if (plain) { *out = start; *n = (uint32_t)(j->p - start); j->p++; return true; }
    char *d = (char *)th_alloc(j->a, (size_t)(j->p - start) + 1), *o = d;
    for (const char *q = start; q < j->p; q++) {
        if (*q != '\\') { *o++ = *q; continue; }
        q++;
        switch (*q) {
        case 'n': *o++ = '\n'; break; case 't': *o++ = '\t'; break; case 'r': *o++ = '\r'; break;
        case 'b': *o++ = '\b'; break; case 'f': *o++ = '\f'; break;
        case 'u': {
            unsigned cp = 0;
            for (int k = 1; k <= 4 && q + k < j->p; k++) { int v = th_hexval(q[k]); cp = cp * 16 + (unsigned)(v < 0 ? 0 : v); }
            q += 4;
            if (cp >= 0xD800 && cp < 0xDC00 && q + 6 < j->p && q[1] == '\\' && q[2] == 'u') {     // a surrogate pair
                unsigned lo = 0;
                for (int k = 3; k <= 6; k++) { int v = th_hexval(q[k]); lo = lo * 16 + (unsigned)(v < 0 ? 0 : v); }
                if (lo >= 0xDC00 && lo < 0xE000) { cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00); q += 6; }
            }
            if (cp < 0x80) *o++ = (char)cp;
            else if (cp < 0x800) { *o++ = (char)(0xC0 | cp >> 6); *o++ = (char)(0x80 | (cp & 63)); }
            else if (cp < 0x10000) { *o++ = (char)(0xE0 | cp >> 12); *o++ = (char)(0x80 | (cp >> 6 & 63)); *o++ = (char)(0x80 | (cp & 63)); }
            else { *o++ = (char)(0xF0 | cp >> 18); *o++ = (char)(0x80 | (cp >> 12 & 63)); *o++ = (char)(0x80 | (cp >> 6 & 63)); *o++ = (char)(0x80 | (cp & 63)); }
            break;
        }
        default: *o++ = *q;
        }
    }
    *out = d; *n = (uint32_t)(o - d);
    j->p++;
    return true;
}
static th_val *th_parse(th_jp *j) {
    th_ws(j);
    if (j->p >= j->e || ++j->depth > 200) return NULL;
    th_val *v = (th_val *)th_alloc(j->a, sizeof *v);
    memset(v, 0, sizeof *v);
    v->raw = j->p;
    char c = *j->p;
    if (c == '"') { v->type = TH_STR; if (!th_str(j, &v->s, &v->n)) return NULL; }
    else if (c == '[' || c == '{') {
        bool obj = c == '{';
        v->type = obj ? TH_OBJ : TH_ARR;
        j->p++;
        uint32_t cap = 0;
        th_ws(j);
        if (j->p < j->e && *j->p == (obj ? '}' : ']')) j->p++;
        else for (;;) {
            const char *k = NULL; uint32_t kn = 0;
            th_ws(j);
            if (obj) {
                if (j->p >= j->e || *j->p != '"' || !th_str(j, &k, &kn)) return NULL;
                th_ws(j);
                if (j->p >= j->e || *j->p++ != ':') return NULL;
            }
            th_val *kid = th_parse(j);
            if (!kid) return NULL;
            if (v->count == cap) {
                uint32_t nc = cap ? cap * 2 : 8;
                th_val **nk = (th_val **)th_alloc(j->a, nc * sizeof *nk);
                if (cap) memcpy(nk, v->kids, cap * sizeof *nk);
                v->kids = nk;
                if (obj) {
                    const char **nkeys = (const char **)th_alloc(j->a, nc * sizeof *nkeys);
                    uint32_t *nkl = (uint32_t *)th_alloc(j->a, nc * sizeof *nkl);
                    if (cap) { memcpy(nkeys, v->keys, cap * sizeof *nkeys); memcpy(nkl, v->klen, cap * sizeof *nkl); }
                    v->keys = nkeys; v->klen = nkl;
                }
                cap = nc;
            }
            if (obj) { v->keys[v->count] = k; v->klen[v->count] = kn; }
            v->kids[v->count++] = kid;
            th_ws(j);
            if (j->p < j->e && *j->p == ',') { j->p++; continue; }
            if (j->p < j->e && *j->p == (obj ? '}' : ']')) { j->p++; break; }
            return NULL;
        }
    } else if (j->e - j->p >= 4 && !memcmp(j->p, "true", 4)) { v->type = TH_TRUE; j->p += 4; }
    else if (j->e - j->p >= 5 && !memcmp(j->p, "false", 5)) { v->type = TH_FALSE; j->p += 5; }
    else if (j->e - j->p >= 4 && !memcmp(j->p, "null", 4)) { v->type = TH_NULL; j->p += 4; }
    else {
        v->type = TH_NUM;
        v->s = j->p;
        while (j->p < j->e && (strchr("+-.eE", *j->p) || (*j->p >= '0' && *j->p <= '9'))) j->p++;
        v->n = (uint32_t)(j->p - v->s);
        if (!v->n) return NULL;
    }
    v->rawn = (uint32_t)(j->p - v->raw);
    j->depth--;
    return v;
}

// ---- templates: parsed once into a list of nodes
enum { TT_TEXT, TT_VAR, TT_RAW, TT_JSON, TT_EACH, TT_IF, TT_UNLESS, TT_ELSE, TT_END, TT_PARTIAL };
typedef struct { int kind; const char *p; uint32_t n; int32_t jump, line; } th_node;
typedef struct th_tpl {
    char *src; size_t srcn;
    th_node *nodes; int nn;
    char dir[1024];                       // for partials
    char path[1024]; int64_t mtime;       // (render_file's cache)
    struct th_tpl *next;
} th_tpl;
static bool th_compile(th_tpl *t) {
    int cap = 64, open[64], depth = 0, line = 1;
    t->nodes = (th_node *)malloc(sizeof(th_node) * (size_t)cap);
    t->nn = 0;
    const char *p = t->src, *e = t->src + t->srcn;
#define TH_ADD(k, a, b) do { if (t->nn == cap) { cap *= 2; t->nodes = (th_node *)realloc(t->nodes, sizeof(th_node) * (size_t)cap); } \
    t->nodes[t->nn++] = (th_node){ (k), (a), (uint32_t)(b), -1, line }; } while (0)
    while (p < e) {
        const char *o = (const char *)memmem(p, (size_t)(e - p), "{{", 2);
        if (!o) { TH_ADD(TT_TEXT, p, e - p); break; }
        if (o > p) TH_ADD(TT_TEXT, p, o - p);
        for (const char *q = p; q < o; q++) if (*q == '\n') line++;
        bool triple = o + 2 < e && o[2] == '{';
        const char *c = o + (triple ? 3 : 2);
        const char *close = (const char *)memmem(c, (size_t)(e - c), triple ? "}}}" : "}}", triple ? 3 : 2);
        if (!close) { snprintf(tern_html_err, sizeof tern_html_err, "line %d: a {{ without }}", line); return false; }
        const char *a = c, *b = close;
        while (a < b && *a == ' ') a++;
        while (b > a && b[-1] == ' ') b--;
        p = close + (triple ? 3 : 2);
        if (triple) { TH_ADD(TT_RAW, a, b - a); continue; }
        if (a < b && *a == '!') continue;                                  // a comment
        if (b - a >= 5 && !memcmp(a, "json ", 5)) { a += 5; while (a < b && *a == ' ') a++; TH_ADD(TT_JSON, a, b - a); continue; }
        if (a < b && *a == '>') { a++; while (a < b && *a == ' ') a++; TH_ADD(TT_PARTIAL, a, b - a); continue; }
        if (a < b && *a == '#') {
            int kind;
            if (b - a > 6 && !memcmp(a, "#each ", 6)) { kind = TT_EACH; a += 6; }
            else if (b - a > 4 && !memcmp(a, "#if ", 4)) { kind = TT_IF; a += 4; }
            else if (b - a > 8 && !memcmp(a, "#unless ", 8)) { kind = TT_UNLESS; a += 8; }
            else { snprintf(tern_html_err, sizeof tern_html_err, "line %d: unknown block {{%.*s}} (use #each, #if, #unless)", line, (int)(b - a), a); return false; }
            while (a < b && *a == ' ') a++;
            if (depth == 64) { snprintf(tern_html_err, sizeof tern_html_err, "line %d: blocks nested too deeply", line); return false; }
            open[depth++] = t->nn;
            TH_ADD(kind, a, b - a);
            continue;
        }
        if (b - a == 4 && !memcmp(a, "else", 4)) {
            if (!depth || (t->nodes[open[depth - 1]].kind != TT_IF && t->nodes[open[depth - 1]].kind != TT_UNLESS)) {
                snprintf(tern_html_err, sizeof tern_html_err, "line %d: {{else}} outside {{#if}}", line);
                return false;
            }
            t->nodes[open[depth - 1]].jump = t->nn;                        // the if jumps here when false
            open[depth - 1] = t->nn;
            TH_ADD(TT_ELSE, a, 0);
            continue;
        }
        if (a < b && *a == '/') {
            if (!depth) { snprintf(tern_html_err, sizeof tern_html_err, "line %d: {{%.*s}} closes nothing", line, (int)(b - a), a); return false; }
            int opener = open[--depth];
            t->nodes[opener].jump = t->nn;
            TH_ADD(TT_END, a, 0);
            t->nodes[t->nn - 1].jump = opener;
            continue;
        }
        TH_ADD(TT_VAR, a, b - a);
    }
#undef TH_ADD
    if (depth) { snprintf(tern_html_err, sizeof tern_html_err, "line %d: {{#...}} is never closed", t->nodes[open[depth - 1]].line); return false; }
    return true;
}
static void th_tpl_free(th_tpl *t) { if (t) { free(t->src); free(t->nodes); free(t); } }

// ---- rendering
typedef struct { th_val *v; int64_t index; } th_scope;
typedef struct { th_scope scopes[64]; int ns; Str_t *out; int depth; th_arena *a; } th_rctx;
static th_val *th_member(th_val *v, const char *k, uint32_t kn) {
    if (!v || v->type != TH_OBJ) return NULL;
    for (uint32_t i = 0; i < v->count; i++) if (v->klen[i] == kn && !memcmp(v->keys[i], k, kn)) return v->kids[i];
    return NULL;
}
static th_val *th_lookup(th_rctx *r, const char *p, uint32_t n) {
    if (n == 1 && *p == '.') return r->scopes[r->ns - 1].v;
    if (n == 6 && !memcmp(p, "@index", 6)) {
        for (int i = r->ns - 1; i >= 0; i--) if (r->scopes[i].index >= 0) {
            char *b = (char *)th_alloc(r->a, 24);
            th_val *v = (th_val *)th_alloc(r->a, sizeof *v);
            memset(v, 0, sizeof *v);
            v->type = TH_NUM; v->s = b; v->n = (uint32_t)tern_itoa(b, r->scopes[i].index);
            return v;
        }
        return NULL;
    }
    const char *dot = (const char *)memchr(p, '.', n);
    uint32_t first = dot ? (uint32_t)(dot - p) : n;
    th_val *v = NULL;
    for (int i = r->ns - 1; i >= 0 && !v; i--) v = th_member(r->scopes[i].v, p, first);
    while (v && dot) {
        const char *s = dot + 1;
        dot = (const char *)memchr(s, '.', (size_t)(p + n - s));
        v = th_member(v, s, (uint32_t)((dot ? dot : p + n) - s));
    }
    return v;
}
static bool th_truthy(th_val *v) {
    if (!v) return false;
    switch (v->type) {
    case TH_NULL: case TH_FALSE: return false;
    case TH_NUM: return !(v->n == 1 && v->s[0] == '0') && strtod(v->s, NULL) != 0;
    case TH_STR: return v->n > 0;
    case TH_ARR: case TH_OBJ: return v->count > 0;
    default: return true;
    }
}
static void th_scalar(Str_t **o, th_val *v, bool escape) {
    if (!v) return;
    switch (v->type) {
    case TH_STR: if (escape) tern_html_esc(o, v->s, v->n); else str_append_raw(o, v->s, v->n); break;
    case TH_NUM: str_append_raw(o, v->s, v->n); break;
    case TH_TRUE: str_append_raw(o, "true", 4); break;
    case TH_FALSE: str_append_raw(o, "false", 5); break;
    case TH_ARR: case TH_OBJ:                                     // as JSON, escaped
        if (escape) tern_html_esc(o, v->raw, v->rawn); else str_append_raw(o, v->raw, v->rawn);
        break;
    default: break;
    }
}
static void th_json_out(Str_t **o, th_val *v) {              // safe inside <script>
    if (!v) { str_append_raw(o, "null", 4); return; }
    const char *p = v->raw, *e = v->raw + v->rawn, *run = p;
    for (; p < e; p++) {                     // (<, > and & only occur inside JSON strings)
        const char *rep = *p == '<' ? "\\u003c" : *p == '>' ? "\\u003e" : *p == '&' ? "\\u0026" : NULL;
        if (!rep) continue;
        str_append_raw(o, run, p - run);
        str_append_raw(o, rep, 6);
        run = p + 1;
    }
    str_append_raw(o, run, e - run);
}
static th_tpl *th_load_file(const char *path);
static bool th_render(th_rctx *r, th_tpl *t, int from, int to) {
    for (int i = from; i < to; i++) {
        th_node *nd = &t->nodes[i];
        switch (nd->kind) {
        case TT_TEXT: str_append_raw(&r->out, nd->p, nd->n); break;
        case TT_VAR: th_scalar(&r->out, th_lookup(r, nd->p, nd->n), true); break;
        case TT_RAW: th_scalar(&r->out, th_lookup(r, nd->p, nd->n), false); break;
        case TT_JSON: th_json_out(&r->out, th_lookup(r, nd->p, nd->n)); break;
        case TT_IF: case TT_UNLESS: {
            bool yes = th_truthy(th_lookup(r, nd->p, nd->n)) == (nd->kind == TT_IF);
            int end = nd->jump;                               // an {{else}} or the {{/if}}
            int close = t->nodes[end].kind == TT_ELSE ? t->nodes[end].jump : end;
            if (t->nodes[end].kind == TT_ELSE) {
                for (int k = end; k < t->nn; k++) if (t->nodes[k].kind == TT_END && t->nodes[k].jump == end) { close = k; break; }
            }
            if (yes) { if (!th_render(r, t, i + 1, end)) return false; }
            else if (t->nodes[end].kind == TT_ELSE) { if (!th_render(r, t, end + 1, close)) return false; }
            i = close;
            break;
        }
        case TT_EACH: {
            th_val *v = th_lookup(r, nd->p, nd->n);
            int end = nd->jump;
            if (v && (v->type == TH_ARR || v->type == TH_OBJ) && r->ns < 64) {
                for (uint32_t k = 0; k < v->count; k++) {
                    r->scopes[r->ns++] = (th_scope){ v->kids[k], (int64_t)k };
                    bool ok = th_render(r, t, i + 1, end);
                    r->ns--;
                    if (!ok) return false;
                }
            }
            i = end;
            break;
        }
        case TT_PARTIAL: {
            if (!t->dir[0] && !t->path[0]) { snprintf(tern_html_err, sizeof tern_html_err, "line %d: {{> %.*s}} works in html.render_file only", nd->line, (int)nd->n, nd->p); return false; }
            if (r->depth > 16) { snprintf(tern_html_err, sizeof tern_html_err, "partials nested too deeply (a loop?)"); return false; }
            char path[2048];
            snprintf(path, sizeof path, "%s/%.*s", t->dir, (int)nd->n, nd->p);
            th_tpl *pt = th_load_file(path);
            if (!pt) return false;
            r->depth++;
            bool ok = th_render(r, pt, 0, pt->nn);
            r->depth--;
            if (!ok) return false;
            break;
        }
        default: break;
        }
    }
    return true;
}
static Str_t *th_render_with(th_tpl *t, const Str_t *data) {
    th_arena a = { 0 };
    th_jp j = { data->data, data->data + data->len, &a, 0 };
    th_val *root = data->len ? th_parse(&j) : NULL;
    if (data->len && !root) {
        th_free(&a);
        snprintf(tern_html_err, sizeof tern_html_err, "the data isn't JSON (pass json.encode(value))");
        return TERN_EMPTY_STR;
    }
    th_rctx *r = (th_rctx *)calloc(1, sizeof *r);
    if (!r) tern_oom();
    r->scopes[0] = (th_scope){ root, -1 };
    r->ns = 1;
    r->out = TERN_EMPTY_STR;
    r->a = &a;
    tern_html_err[0] = 0;
    bool ok = th_render(r, t, 0, t->nn);
    Str_t *out = r->out;
    free(r);
    th_free(&a);
    if (!ok) { rl_s(out); return TERN_EMPTY_STR; }
    return out;
}
// html.render(template, data_json): "" with html.error() set if the template is broken
static Str_t *tern_html_render(const Str_t *tpl, const Str_t *data) {
    th_tpl t;
    memset(&t, 0, sizeof t);
    t.src = (char *)tpl->data;
    t.srcn = tpl->len;
    tern_html_err[0] = 0;
    if (!th_compile(&t)) { free(t.nodes); return TERN_EMPTY_STR; }
    Str_t *out = th_render_with(&t, data);
    free(t.nodes);
    return out;
}
// template files are parsed once and kept (reloaded when the file changes)
static th_tpl *th_files;
static int th_files_lock;
static th_tpl *th_load_file(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) { snprintf(tern_html_err, sizeof tern_html_err, "can't read the template %s", path); return NULL; }
#ifdef __APPLE__
    int64_t mt = (int64_t)st.st_mtimespec.tv_sec * 1000000000 + st.st_mtimespec.tv_nsec;
#else
    int64_t mt = (int64_t)st.st_mtim.tv_sec * 1000000000 + st.st_mtim.tv_nsec;
#endif
    tern_lock(&th_files_lock);
    for (th_tpl *t = th_files; t; t = t->next)
        if (!strcmp(t->path, path) && t->mtime == mt) { tern_unlock(&th_files_lock); return t; }
    tern_unlock(&th_files_lock);
    FILE *f = fopen(path, "rb");
    if (!f) { snprintf(tern_html_err, sizeof tern_html_err, "can't read the template %s", path); return NULL; }
    th_tpl *t = (th_tpl *)calloc(1, sizeof *t);
    t->srcn = (size_t)st.st_size;
    t->src = (char *)malloc(t->srcn + 1);
    t->srcn = fread(t->src, 1, t->srcn, f);
    fclose(f);
    snprintf(t->path, sizeof t->path, "%s", path);
    snprintf(t->dir, sizeof t->dir, "%s", path);
    char *slash = strrchr(t->dir, '/');
    if (slash) *slash = 0; else snprintf(t->dir, sizeof t->dir, ".");
    t->mtime = mt;
    if (!th_compile(t)) {
        char e[256];
        snprintf(e, sizeof e, "%s", tern_html_err);
        snprintf(tern_html_err, sizeof tern_html_err, "%s: %s", path, e);
        th_tpl_free(t);
        return NULL;
    }
    tern_lock(&th_files_lock);             // (an older version of it stays allocated: renders may be using it)
    t->next = th_files;
    th_files = t;
    tern_unlock(&th_files_lock);
    return t;
}
static Str_t *tern_html_render_file(const Str_t *path, const Str_t *data) {
    char p[1024];
    snprintf(p, sizeof p, "%.*s", (int)path->len, path->data);
    tern_html_err[0] = 0;
    th_tpl *t = th_load_file(p);
    if (!t) return TERN_EMPTY_STR;
    return th_render_with(t, data);
}
