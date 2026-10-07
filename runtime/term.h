// Tern runtime: import term. Whether a stream is a terminal, its size, and reading a line
// without echo. On WebAssembly there is no ioctl: the size is unknown (-1) and a password
// prompt reads a plain line.
#ifndef __wasm__
#include <sys/ioctl.h>
#include <termios.h>
#endif

static bool tern_term_isatty(int64_t fd) { return isatty((int)fd) == 1; }

// rows << 16 | columns of the terminal on stdout (else stderr, else stdin), or -1
static int64_t tern_term_size(void) {
#ifndef __wasm__
    struct winsize w;
    for (int fd = 1; fd >= 0; fd = fd == 1 ? 2 : fd == 2 ? 0 : -1) {
        if (ioctl(fd, TIOCGWINSZ, &w) == 0 && w.ws_col > 0) return (int64_t)w.ws_row << 16 | w.ws_col;
        if (fd == 0) break;
    }
#endif
    return -1;
}

// prompt on stderr, then a line from stdin with echo off (if stdin is a terminal), without
// its line end; "" at the end of input
static Str_t *tern_term_secret(const Str_t *prompt) {
    fwrite(prompt->data, 1, prompt->len, stderr);
    fflush(stderr);
    bool off = false;
#ifndef __wasm__
    struct termios old, quiet;
    if (isatty(0) && tcgetattr(0, &old) == 0) {
        quiet = old;
        quiet.c_lflag &= ~(tcflag_t)ECHO;
        off = tcsetattr(0, TCSANOW, &quiet) == 0;   // (not TCSAFLUSH: keep what was typed or pasted ahead)
    }
#endif
    Str_t *out = TERN_EMPTY_STR;
    int c;
    while ((c = getchar()) != EOF && c != '\n') { char ch = (char)c; str_append_raw(&out, &ch, 1); }
    if (out->len && out->data[out->len - 1] == '\r') out->len--;
#ifndef __wasm__
    if (off) { tcsetattr(0, TCSANOW, &old); fputc('\n', stderr); }
#endif
    return out;
}

// colors on stdout: decided once (a terminal, NO_COLOR unset, TERM not "dumb"; FORCE_COLOR
// wins), until term.set_color says otherwise
static int tern_term_color = -1;
static bool tern_term_color_on(void) {
    int c = __atomic_load_n(&tern_term_color, __ATOMIC_RELAXED);
    if (c < 0) {
        const char *force = getenv("FORCE_COLOR"), *no = getenv("NO_COLOR"), *t = getenv("TERM");
        if (force && *force && strcmp(force, "0") != 0) c = 1;
        else if (no && *no) c = 0;
        else if (t && strcmp(t, "dumb") == 0) c = 0;
        else c = isatty(1) == 1;
        __atomic_store_n(&tern_term_color, c, __ATOMIC_RELAXED);
    }
    return c == 1;
}
static void tern_term_set_color(bool on) { __atomic_store_n(&tern_term_color, on ? 1 : 0, __ATOMIC_RELAXED); }

// s without ANSI escape sequences (CSI "ESC [ ... final byte", and OSC "ESC ] ... BEL/ST")
static Str_t *tern_term_strip(Str_t *s) {
    const char *p = s->data;
    uint32_t n = s->len;
    if (!memchr(p, 0x1b, n)) return str_share(s);
    Str_t *o = str_new(n);
    char *w = o->data;
    for (uint32_t i = 0; i < n; i++) {
        if (p[i] != 0x1b) { *w++ = p[i]; continue; }
        if (i + 1 < n && p[i + 1] == '[') {
            i += 2;
            while (i < n && !((unsigned char)p[i] >= 0x40 && (unsigned char)p[i] <= 0x7e)) i++;
        } else if (i + 1 < n && p[i + 1] == ']') {
            i += 2;
            while (i < n && p[i] != 7 && !(p[i] == 0x1b && i + 1 < n && p[i + 1] == '\\')) i++;
            if (i < n && p[i] == 0x1b) i++;
        } else if (i + 1 < n) i++;                 // a two-byte escape (ESC c, ESC 7, ...)
    }
    o->len = (uint32_t)(w - o->data);
    return o;
}

// s to stderr as it is (no line end), at once: a progress line rewritten with "\r"
static void tern_term_ewrite(const Str_t *s) { fwrite(s->data, 1, s->len, stderr); fflush(stderr); }

// term.read_line: a line from stdin with editing when stdin and stderr are terminals: arrows,
// Home/End, Ctrl-A/E/B/F/K/U/W/L, Backspace/Delete, Up/Down through the lines read before
// (by this process), Tab as four spaces. The prompt goes to stderr. Returns the line with its
// "\n", "" at the end of input (Ctrl-D on an empty line); Ctrl-C returns "\x03". Otherwise (a
// pipe, a file, WebAssembly) it reads a plain line the same way.
static pthread_mutex_t tern_term_hist_mu = PTHREAD_MUTEX_INITIALIZER;
typedef struct { char *p; uint32_t n; } tern_term_line;
static tern_term_line *tern_term_hist;               // the lines returned, oldest first (malloc'd:
                                                     // kept for the process, outside Tern's heap)
static int64_t tern_term_hist_n, tern_term_hist_cap;

static void tern_term_hist_add(const char *p, uint32_t n) {
    if (n == 0) return;
    pthread_mutex_lock(&tern_term_hist_mu);
    tern_term_line *last = tern_term_hist_n ? &tern_term_hist[tern_term_hist_n - 1] : NULL;
    if (!(last && last->n == n && memcmp(last->p, p, n) == 0)) {
        if (tern_term_hist_n == tern_term_hist_cap) {
            tern_term_hist_cap = tern_term_hist_cap ? tern_term_hist_cap * 2 : 64;
            tern_term_hist = realloc(tern_term_hist, (size_t)tern_term_hist_cap * sizeof *tern_term_hist);
        }
        char *c = malloc(n);
        memcpy(c, p, n);
        tern_term_hist[tern_term_hist_n++] = (tern_term_line){c, n};
    }
    pthread_mutex_unlock(&tern_term_hist_mu);
}

static Str_t *tern_term_plain_line(void) {
    Str_t *out = TERN_EMPTY_STR;
    int c;
    while ((c = getchar()) != EOF) {
        char ch = (char)c;
        str_append_raw(&out, &ch, 1);
        if (c == '\n') break;
    }
    return out;
}

#ifndef __wasm__
typedef struct { char *b; uint32_t len, cap, pos; } tern_term_buf;

static void tern_term_set(tern_term_buf *e, const char *p, uint32_t n) {
    if (n + 1 > e->cap) { e->cap = n + 64; e->b = realloc(e->b, e->cap); }
    memcpy(e->b, p, n);
    e->len = e->pos = n;
}

static void tern_term_insert(tern_term_buf *e, const char *p, uint32_t n) {
    if (e->len + n + 1 > e->cap) { e->cap = (e->len + n) * 2 + 64; e->b = realloc(e->b, e->cap); }
    memmove(e->b + e->pos + n, e->b + e->pos, e->len - e->pos);
    memcpy(e->b + e->pos, p, n);
    e->len += n;
    e->pos += n;
}

static void tern_term_cut(tern_term_buf *e, uint32_t from, uint32_t to) {   // removes [from, to)
    memmove(e->b + from, e->b + to, e->len - to);
    e->len -= to - from;
    e->pos = from;
}

static bool tern_term_cont(char c) { return ((unsigned char)c & 0xc0) == 0x80; }
static uint32_t tern_term_prev(tern_term_buf *e, uint32_t i) { while (i > 0 && tern_term_cont(e->b[--i])) {} return i; }
static uint32_t tern_term_next(tern_term_buf *e, uint32_t i) { if (i < e->len) i++; while (i < e->len && tern_term_cont(e->b[i])) i++; return i; }

static uint32_t tern_term_cols(const char *p, uint32_t n) {     // characters, not bytes; escapes take none
    uint32_t c = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (p[i] == 0x1b && i + 1 < n && p[i + 1] == '[') {
            i += 2;
            while (i < n && !((unsigned char)p[i] >= 0x40 && (unsigned char)p[i] <= 0x7e)) i++;
            continue;
        }
        if (!tern_term_cont(p[i])) c++;
    }
    return c;
}

// The line is redrawn whole after each key; when it is wider than the terminal, the part
// around the cursor is shown.
static void tern_term_draw(const Str_t *prompt, tern_term_buf *e) {
    struct winsize w;
    uint32_t width = ioctl(2, TIOCGWINSZ, &w) == 0 && w.ws_col > 0 ? w.ws_col : 80;
    uint32_t pc = tern_term_cols(prompt->data, prompt->len);
    uint32_t room = width > pc + 1 ? width - pc - 1 : 1;
    uint32_t start = 0;
    while (tern_term_cols(e->b + start, e->pos - start) >= room) start = tern_term_next(e, start);
    uint32_t end = start, shown = 0;
    while (end < e->len && shown < room) { end = tern_term_next(e, end); shown++; }
    fputc('\r', stderr);
    fwrite(prompt->data, 1, prompt->len, stderr);
    fwrite(e->b + start, 1, end - start, stderr);
    char tail[32];
    int n = snprintf(tail, sizeof tail, "\x1b[K\r\x1b[%uC", pc + tern_term_cols(e->b + start, e->pos - start));
    if (pc + tern_term_cols(e->b + start, e->pos - start) == 0) n = 4;   // (no move: "\x1b[0C" moves one)
    fwrite(tail, 1, (size_t)n, stderr);
    fflush(stderr);
}

static int tern_term_key(void) {
    unsigned char c;
    ssize_t r;
    do r = read(0, &c, 1); while (r < 0 && errno == EINTR);
    return r == 1 ? c : -1;
}
#endif

static Str_t *tern_term_read_line(const Str_t *prompt) {
    fflush(stdout);
#ifndef __wasm__
    struct termios old, raw;
    if (isatty(0) && isatty(2) && tcgetattr(0, &old) == 0) {
        raw = old;
        raw.c_iflag &= ~(tcflag_t)(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
        raw.c_lflag &= ~(tcflag_t)(ECHO | ICANON | IEXTEN | ISIG);
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;
        if (tcsetattr(0, TCSANOW, &raw) == 0) {
            tern_term_buf e = {0};
            tern_term_set(&e, "", 0);
            pthread_mutex_lock(&tern_term_hist_mu);
            int64_t at = tern_term_hist_n;              // tern_term_hist_n: the line being typed
            pthread_mutex_unlock(&tern_term_hist_mu);
            char *draft = NULL;                         // what was typed before Up was pressed
            uint32_t draft_n = 0;
            const char *result = NULL;                  // "\n" done, "" end of input, "\x03" Ctrl-C
            tern_term_draw(prompt, &e);
            while (!result) {
                int c = tern_term_key();
                int64_t to = at;                        // a history move: the entry to show
                switch (c) {
                case -1: result = ""; break;
                case '\r': case '\n': result = "\n"; break;
                case 3: result = "\x03"; break;
                case 4:                                 // Ctrl-D: end of input, or delete
                    if (e.len == 0) result = "";
                    else if (e.pos < e.len) tern_term_cut(&e, e.pos, tern_term_next(&e, e.pos));
                    break;
                case 1: e.pos = 0; break;
                case 5: e.pos = e.len; break;
                case 2: e.pos = tern_term_prev(&e, e.pos); break;
                case 6: e.pos = tern_term_next(&e, e.pos); break;
                case 11: e.len = e.pos; break;
                case 21: tern_term_cut(&e, 0, e.pos); break;
                case 23: {                              // Ctrl-W: the word before the cursor
                    uint32_t i = e.pos;
                    while (i > 0 && e.b[i - 1] == ' ') i--;
                    while (i > 0 && e.b[i - 1] != ' ') i--;
                    tern_term_cut(&e, i, e.pos);
                    break;
                }
                case 12: fputs("\x1b[H\x1b[2J", stderr); break;
                case 16: to = at - 1; break;
                case 14: to = at + 1; break;
                case 127: case 8:
                    if (e.pos > 0) tern_term_cut(&e, tern_term_prev(&e, e.pos), e.pos);
                    break;
                case '\t': tern_term_insert(&e, "    ", 4); break;
                case 27: {                              // ESC [ A, ESC [ 3 ~, ESC O H ...
                    int a = tern_term_key(), b = a == '[' || a == 'O' ? tern_term_key() : -1;
                    if (b >= '0' && b <= '9') {
                        int d = tern_term_key();
                        while (d >= '0' && d <= '9') d = tern_term_key();
                        if (d == ';') { d = tern_term_key(); d = tern_term_key(); }   // ESC [ 1 ; 5 C
                        if (d == '~' && b == '3' && e.pos < e.len) tern_term_cut(&e, e.pos, tern_term_next(&e, e.pos));
                        if (d == '~' && (b == '1' || b == '7')) e.pos = 0;
                        if (d == '~' && (b == '4' || b == '8')) e.pos = e.len;
                        if (d == 'C') e.pos = tern_term_next(&e, e.pos);
                        if (d == 'D') e.pos = tern_term_prev(&e, e.pos);
                        break;
                    }
                    if (b == 'A') to = at - 1;
                    if (b == 'B') to = at + 1;
                    if (b == 'C') e.pos = tern_term_next(&e, e.pos);
                    if (b == 'D') e.pos = tern_term_prev(&e, e.pos);
                    if (b == 'H') e.pos = 0;
                    if (b == 'F') e.pos = e.len;
                    break;
                }
                default:
                    if (c >= 32) { char ch = (char)c; tern_term_insert(&e, &ch, 1); }
                }
                if (to != at) {
                    pthread_mutex_lock(&tern_term_hist_mu);
                    if (to >= 0 && to <= tern_term_hist_n) {
                        if (at == tern_term_hist_n) {
                            free(draft);
                            draft = malloc(e.len + 1);
                            memcpy(draft, e.b, e.len);
                            draft_n = e.len;
                        }
                        if (to == tern_term_hist_n) tern_term_set(&e, draft ? draft : "", draft_n);
                        else tern_term_set(&e, tern_term_hist[to].p, tern_term_hist[to].n);
                        at = to;
                    }
                    pthread_mutex_unlock(&tern_term_hist_mu);
                }
                if (!result) tern_term_draw(prompt, &e);
            }
            e.pos = e.len;
            tern_term_draw(prompt, &e);
            tcsetattr(0, TCSANOW, &old);
            fputs(*result == 3 ? "^C\r\n" : "\r\n", stderr);
            fflush(stderr);
            Str_t *out = TERN_EMPTY_STR;
            if (*result == '\n') {
                tern_term_hist_add(e.b, e.len);
                str_append_raw(&out, e.b, e.len);
                str_append_raw(&out, "\n", 1);
            } else if (*result == 3) str_append_raw(&out, "\x03", 1);
            free(e.b);
            free(draft);
            return out;
        }
    }
#endif
    fwrite(prompt->data, 1, prompt->len, stderr);
    fflush(stderr);
    return tern_term_plain_line();
}
