# Part of ternc, the Tern compiler. See compiler/__init__.py for the layout.
from ..types import *  # noqa: F401,F403
from .names import *  # noqa: F401,F403

WEB_HANDLER = 'fn(web.Request)web.Response'
WEB_WS = 'fn(web.Request,web.Socket)'
WEB_SSE = 'fn(web.Request,web.Stream)'


class WebMixin:
    """The glue between the web framework's C server (runtime/web.h) and Tern handlers
    (std/web.tn): it builds a web.Request from a parsed request, calls the handler
    closure, serializes the web.Response, and for WebSocket / event-stream responses runs
    the route's socket handler. A runtime error in a handler answers 500 (or, once a
    socket is open, closes it) and the connection's task carries on."""

    def web_glue(self):
        rq, rs = self.ctype('web.Request'), self.ctype('web.Response')
        sk, sm = self.ctype('web.Socket'), self.ctype('web.Stream')
        hc, wc, sc = (mangle(t) + '_code' for t in (WEB_HANDLER, WEB_WS, WEB_SSE))
        rl_rq, rl_rs = 'rl_' + mangle('web.Request'), 'rl_' + mangle('web.Response')
        return f"""static void tern_web_invoke(web_conn *c, web_req *r, web_route *rt, tern_fnv *h, Str_t *params) {{
    {rq} req = {{ .method = tern_enc(web_method_str(r)), .path = tern_enc(str_from(r->path.p, r->path.n)),
        .raw_query = tern_enc(str_from(r->query.p, r->query.n)), .head = tern_enc(str_from(r->head.p, r->head.n)),
        .body = tern_enc(str_from(r->body.p, r->body.n)), .params = tern_enc(params), .ctx = 0 }};
    tern_jmp_buf *saved = tern_catch;
    tern_catch = &c->jb;
    if (tern_setjmp(c->jb)) {{              // a runtime error in the handler: 500, keep serving
        tern_catch = saved;
        web_fail_500(c, r);
        {rl_rq}(req);
        return;
    }}
    {rs} res = (({hc})h->code)(h, req);
    tern_catch = saved;
    int64_t up = res.upgrade, st = res.status;
    web_respond(c, r, st, (Str_t*)tern_dec(res.content_type), (Str_t*)tern_dec(res.headers), (Str_t*)tern_dec(res.body), up);
    {rl_rs}(res);
    if ((up == 1 && st == 101) || (up == 2 && st == 200)) {{
        if (rt) {{                            // hand the request to web_conn_main, which runs the session
            c->pend_kind = (int)up;
            c->pend_rt = rt;
            memcpy(c->pend_req, &req, sizeof req);
            return;
        }}
        c->closing = true;
    }}
    {rl_rq}(req);
}}
_Static_assert(sizeof({rq}) <= sizeof(((web_conn *)0)->pend_req), "web.Request outgrew web_conn.pend_req");
// a WebSocket / event-stream session: the route's socket handler takes over the connection
static void tern_web_session(web_conn *c) {{
    {rq} req;
    memcpy(&req, c->pend_req, sizeof req);
    web_route *rt = c->pend_rt;
    int kind = c->pend_kind;
    c->pend_kind = 0;
    uint32_t gen = web_upgrade_begin(c, kind);
    tern_jmp_buf *saved = tern_catch;
    tern_catch = &c->jb;
    if (!tern_setjmp(c->jb)) {{
        if (kind == 1) {{ {sk} so = {{ .fd = c->fd, .gen = gen }}; (({wc})rt->ws->code)(rt->ws, req, so); }}
        else {{ {sm} so = {{ .fd = c->fd, .gen = gen }}; (({sc})rt->sse->code)(rt->sse, req, so); }}
    }} else {{
        fflush(stdout);
        fprintf(stderr, "web: %s handler failed: %s\\n", kind == 1 ? "websocket" : "event stream", tern_panic_msg);
    }}
    tern_catch = saved;
    web_upgrade_end(c, kind);
    {rl_rq}(req);
}}
"""
