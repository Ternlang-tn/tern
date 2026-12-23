# (temporary) win.h with a trace of the sockets' calls: the last ones are printed once nothing moves
undef $/; $_ = <STDIN>;
s/(static ssize_t tern_w_read\(int fd)/static struct { const char *what; int fd; long long a, b; void *op; } tern_x[1 << 20];\nstatic long tern_xn;\nstatic void tern_xt(const char *what, int fd, long long a, long long b, void *op) { long i = InterlockedIncrement(&tern_xn) - 1; if (i < 1 << 20) { tern_x[i].what = what; tern_x[i].fd = fd; tern_x[i].a = a; tern_x[i].b = b; tern_x[i].op = op; } }\n$1/ or die 1;
s/(int r = recv\(tern_w_sock\(fd\), \(char \*\)p, \(int\)n, 0\);)/$1 { DWORD xe = WSAGetLastError(); tern_xt("recv", fd, n, r < 0 ? -(long long)xe : r, 0); WSASetLastError(xe); }/ or die 2;
s/(int r = send\(tern_w_sock\(fd\), \(const char \*\)p, \(int\)n, 0\);)/$1 { DWORD xe = WSAGetLastError(); tern_xt("send", fd, n, r < 0 ? -(long long)xe : r, 0); WSASetLastError(xe); }/ or die 3;
s/(    if \(st != 0 && st != \(NTSTATUS\)0x103\) \{ free\(op\); return false; \})/    tern_xt(wr ? "ask write" : "ask read", fd, st, base == s, op);\n$1/ or die 4;
s/    return GetQueuedCompletionStatusEx\(w->iocp, e, \(ULONG\)max, &n, ms, FALSE\) \? \(int\)n : 0;/
    int got = GetQueuedCompletionStatusEx(w->iocp, e, (ULONG)max, &n, ms, FALSE) ? (int)n : 0;
    static int quiet, done;
    for (int i = 0; i < got; i++) {
        tern_afd_op *op = (tern_afd_op *)(void *)e[i].lpOverlapped;
        if (op) { tern_xt(op->wr ? "answer write" : "answer read", 0, op->iosb.Status, op->info.NumberOfHandles ? op->info.Handles[0].Events : -1, op); quiet = 0; }
    }
    if (!got && ms >= 50 && ++quiet == 12 && !done++) {
        long k = tern_xn, from = k > 90 ? k - 90 : 0;
        for (long i = 0; i < 24 && i < from; i++) fprintf(stderr, "%6ld %-12s fd %d %lld %lld %p\\n", i, tern_x[i].what, tern_x[i].fd, tern_x[i].a, tern_x[i].b, tern_x[i].op);
        for (long i = from; i < k; i++) fprintf(stderr, "%6ld %-12s fd %d %lld %lld %p\\n", i, tern_x[i].what, tern_x[i].fd, tern_x[i].a, tern_x[i].b, tern_x[i].op);
        int seen[8], ns = 0;
        for (long i = 0; i < k; i++) {
            int f = tern_x[i].fd, j = 0;
            while (j < ns && seen[j] != f) j++;
            if (f && j == ns && ns < 8) {
                seen[ns++] = f;
                SOCKET q = tern_w_sock(f); fd_set rs, ws; FD_ZERO(&rs); FD_ZERO(&ws); FD_SET(q, &rs); FD_SET(q, &ws);
                struct timeval z = { 0, 0 }; u_long c = 0; ioctlsocket(q, FIONREAD, &c); select(0, &rs, &ws, NULL, &z);
                fprintf(stderr, "fd %d: %lu bytes to read, select says read %d write %d\\n", f, c, FD_ISSET(q, &rs) ? 1 : 0, FD_ISSET(q, &ws) ? 1 : 0);
            }
        }
        fflush(stderr);
    }
    return got;/ or die 5;
print;
