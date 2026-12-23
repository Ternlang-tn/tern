// Tern runtime: import term. Only the system calls; the module (colors, the line editor, its
// history) is Tern, library/std/term.tn. On WebAssembly there is no ioctl or termios: the size
// is unknown (-1) and the terminal modes can't be set, so term reads plain lines.
#if !defined(__wasm__) && !defined(_WIN32)
#include <sys/ioctl.h>
#include <termios.h>
#endif

static bool tern_term_isatty(int64_t fd) { return isatty((int)fd) == 1; }

// rows << 16 | columns of the terminal on fd, or -1
static int64_t tern_term_winsize(int64_t fd) {
#ifdef _WIN32
    CONSOLE_SCREEN_BUFFER_INFO b;
    if (GetConsoleScreenBufferInfo(tern_w_handle((int)fd), &b))
        return (int64_t)(b.srWindow.Bottom - b.srWindow.Top + 1) << 16 | (b.srWindow.Right - b.srWindow.Left + 1);
#elif !defined(__wasm__)
    struct winsize w;
    if (ioctl((int)fd, TIOCGWINSZ, &w) == 0 && w.ws_col > 0) return (int64_t)w.ws_row << 16 | w.ws_col;
#endif
    (void)fd;
    return -1;
}

// stdin's terminal mode: 1 no echo, 2 raw (bytes as typed: no echo, no line editing, no
// signals from Ctrl-C), 0 back to how it was before the first change. False if stdin isn't
// a terminal or the mode can't be set.
#ifdef _WIN32
static DWORD tern_term_saved;
static bool tern_term_changed;
#elif !defined(__wasm__)
static struct termios tern_term_saved;
static bool tern_term_changed;
#endif
static bool tern_term_mode(int64_t mode) {
#ifdef _WIN32
    HANDLE h = tern_w_handle(0);
    if (mode == 0) {
        if (!tern_term_changed) return true;
        tern_term_changed = false;
        return SetConsoleMode(h, tern_term_saved) != 0;
    }
    DWORD m;
    if (!GetConsoleMode(h, &m)) return false;
    if (!tern_term_changed) tern_term_saved = m;
    else m = tern_term_saved;
    // (raw: arrow keys and the like come as the escape sequences a Unix terminal sends)
    if (mode == 1) m &= ~(DWORD)ENABLE_ECHO_INPUT;
    else m = (m & ~(DWORD)(ENABLE_ECHO_INPUT | ENABLE_LINE_INPUT | ENABLE_PROCESSED_INPUT)) | ENABLE_VIRTUAL_TERMINAL_INPUT;
    if (!SetConsoleMode(h, m)) return false;
    tern_term_changed = true;
    return true;
#elif !defined(__wasm__)
    if (mode == 0) {
        if (!tern_term_changed) return true;
        tern_term_changed = false;
        return tcsetattr(0, TCSANOW, &tern_term_saved) == 0;
    }
    struct termios t;
    if (!isatty(0) || tcgetattr(0, &t) != 0) return false;
    if (!tern_term_changed) tern_term_saved = t;
    else t = tern_term_saved;
    if (mode == 1) t.c_lflag &= ~(tcflag_t)ECHO;
    else {
        t.c_iflag &= ~(tcflag_t)(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
        t.c_lflag &= ~(tcflag_t)(ECHO | ICANON | IEXTEN | ISIG);
        t.c_cc[VMIN] = 1;
        t.c_cc[VTIME] = 0;
    }
    if (tcsetattr(0, TCSANOW, &t) != 0) return false;   // (not TCSAFLUSH: keep what was typed ahead)
    tern_term_changed = true;
    return true;
#else
    return mode == 0;
#endif
}

// the next byte of stdin (from os.read_line's buffer first), or -1 at the end of input
static int64_t tern_term_key(void) {
    if (tern_stdin_off < tern_stdin_len || tern_stdin_fill()) return (unsigned char)tern_stdin_buf[tern_stdin_off++];
    return -1;
}

// s to stderr as it is (no line end), at once: a progress line rewritten with "\r"
static void tern_term_ewrite(const Str_t *s) { fwrite(s->data, 1, s->len, stderr); fflush(stderr); }
