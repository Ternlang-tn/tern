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
