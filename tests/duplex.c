// One loopback connection used both ways at once, in plain Winsock (no Tern): which settings and
// which way of waiting stall it. duplex.exe [REPEATS]
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <windows.h>
#include <mmsystem.h>
#include <winternl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#ifndef SIO_TCP_INITIAL_RTO
#define SIO_TCP_INITIAL_RTO _WSAIOW(IOC_VENDOR, 17)
#endif
#ifndef SIO_BASE_HANDLE
#define SIO_BASE_HANDLE 0x48000022
#endif
typedef struct { HANDLE Handle; ULONG Events; NTSTATUS Status; } afd_h;
typedef struct { LARGE_INTEGER Timeout; ULONG n; ULONG Exclusive; afd_h h[1]; } afd_info;
typedef struct { IO_STATUS_BLOCK iosb; afd_info info; } afd_op;
typedef struct { HANDLE iocp, afd[32]; int nafd; unsigned nreq; } port;
enum { ROTATE = 1, LINES = 2, CONNECT = 4, TIMER = 8, SMALL = 16, ONE = 32, SKIP = 64 };   // SMALL: read 8 KB at a time; SKIP: after a short read, wait before reading again
static int how;
static const bool use_afd = true;
static volatile LONG64 csent, srecv, ssent, crecv;
static volatile LONG stop, waits, again;
static void port_afd(port *w) {
    static const wchar_t name[] = L"\\Device\\Afd\\Test";
    UNICODE_STRING us = { sizeof name - 2, sizeof name, (wchar_t *)name };
    OBJECT_ATTRIBUTES oa = { .Length = sizeof oa, .ObjectName = &us };
    IO_STATUS_BLOCK io;
    HANDLE h;
    if (NtCreateFile(&h, SYNCHRONIZE, &oa, &io, NULL, 0, 3, 1, 0, NULL, 0)) { puts("no afd"); exit(3); }
    CreateIoCompletionPort(h, w->iocp, 1, 0);
    SetFileCompletionNotificationModes(h, 2);
    w->afd[w->nafd++] = h;
}
static void port_init(port *w) {
    memset(w, 0, sizeof *w);
    w->iocp = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 1);
    port_afd(w);
}
// until s can be read / written; after 3 s without an answer, says so and tries the call anyway
static void wait_for(port *w, SOCKET s, bool wr, const char *who) {
    InterlockedIncrement(&waits);
    if (!use_afd) {
        while (!stop) {
            fd_set f; FD_ZERO(&f); FD_SET(s, &f);
            struct timeval tv = { 3, 0 };
            if (select(0, wr ? NULL : &f, wr ? &f : NULL, NULL, &tv) != 0) return;
        }
        return;
    }
    afd_op *op = calloc(1, sizeof *op);
    op->info.Timeout.QuadPart = INT64_MAX;
    op->info.n = 1;
    op->info.h[0].Handle = (HANDLE)s;
    op->info.h[0].Events = 0x10 | 0x20 | 0x100 | (wr ? 4 : 1 | 8 | 0x80);
    op->iosb.Status = (NTSTATUS)0x103;
    int g = how & ROTATE ? w->nreq++ / 32 % 32 : 0;
    if (g >= w->nafd) port_afd(w);
    NTSTATUS st = NtDeviceIoControlFile(w->afd[g], NULL, NULL, op, &op->iosb, 0x12024, &op->info, sizeof op->info, &op->info, sizeof op->info);
    if (st != 0 && st != (NTSTATUS)0x103) { printf("poll: %lx\n", (unsigned long)st); exit(3); }
    for (;;) {
        OVERLAPPED_ENTRY e[8];
        ULONG n = 0;
        if (GetQueuedCompletionStatusEx(w->iocp, e, 8, &n, 500, FALSE) && n) { free(op); return; }
        if (stop) return;
    }
}
static bool put(port *w, SOCKET s, const char *p, int n, volatile LONG64 *c, const char *who) {
    while (n > 0 && !stop) {
        int r = send(s, p, n, 0);
        if (r > 0) { p += r; n -= r; InterlockedAdd64(c, r); continue; }
        if (WSAGetLastError() != WSAEWOULDBLOCK) return false;
        InterlockedIncrement(&again);
        wait_for(w, s, true, who);
    }
    return n == 0;
}
static int get(port *w, SOCKET s, char *p, int n, volatile LONG64 *c, const char *who) {
    static __thread bool drained;
    if (how & SMALL) n = 8192;
    if (how & SKIP && drained) { drained = false; wait_for(w, s, false, who); }
    while (!stop) {
        int r = recv(s, p, n, 0);
        if (r >= 0) { drained = r < n; InterlockedAdd64(c, r); return r; }
        if (WSAGetLastError() != WSAEWOULDBLOCK) return -1;
        wait_for(w, s, false, who);
    }
    return -1;
}
static SOCKET cs, ss;
static LONG64 total;
static DWORD WINAPI sender(void *a) {
    (void)a;
    port w; port_init(&w);
    char line[400]; memset(line, 'x', sizeof line);
    for (int i = 0; i < 20000 && !stop; i++) put(&w, cs, line, 8 + i % 300, &csent, "client writer");
    return 0;
}
static DWORD WINAPI echo(void *a) {
    (void)a;
    port w; port_init(&w);
    static char b[65536];
    while (srecv < total && !stop) { int n = get(&w, ss, b, sizeof b, &srecv, "server reader"); if (n <= 0) break; 
        if (!(how & LINES)) { put(&w, ss, b, n, &ssent, "server writer"); continue; }
        for (int at = 0; at < n; at += 157) put(&w, ss, b + at, n - at < 157 ? n - at : 157, &ssent, "server writer"); }
    return 0;
}
static DWORD WINAPI reader(void *a) {
    (void)a;
    port w; port_init(&w);
    static char b[65536];
    while (crecv < total && !stop) if (get(&w, cs, b, sizeof b, &crecv, "client reader") <= 0) break;
    return 0;
}
// all of it on one thread, taking turns, as tasks on one worker do
static DWORD WINAPI all(void *a) {
    (void)a;
    static char b[65536], line[400];
    port w; port_init(&w);
    SOCKET s[2] = { ss, cs };
    afd_op *op[2] = { 0 };
    int i = 0;
    while (crecv < total && !stop) {
        for (int k = 0; k < 64 && i < 20000; k++, i++) put(&w, cs, line, 8 + i % 300, &csent, "client writer");
        for (int k = 0; k < 2; k++) {
            if (op[k]) continue;
            int n = recv(s[k], b, sizeof b, 0);
            if (n > 0 && k) InterlockedAdd64(&crecv, n);
            else if (n > 0) { InterlockedAdd64(&srecv, n); for (int at = 0; at < n; at += 157) put(&w, ss, b + at, n - at < 157 ? n - at : 157, &ssent, "server writer"); }
            else {
                afd_op *o = op[k] = calloc(1, sizeof *o);
                o->info.Timeout.QuadPart = INT64_MAX; o->info.n = 1; o->info.h[0].Handle = (HANDLE)s[k]; o->info.h[0].Events = 0x10 | 0x20 | 0x100 | 1 | 8 | 0x80;
                o->iosb.Status = (NTSTATUS)0x103;
                int g = how & ROTATE ? w.nreq++ / 32 % 32 : 0;
                if (g >= w.nafd) port_afd(&w);
                InterlockedIncrement(&waits);
                NtDeviceIoControlFile(w.afd[g], NULL, NULL, o, &o->iosb, 0x12024, &o->info, sizeof o->info, &o->info, sizeof o->info);
            }
        }
        OVERLAPPED_ENTRY e[8]; ULONG n = 0;
        if (GetQueuedCompletionStatusEx(w.iocp, e, 8, &n, op[0] && op[1] && i == 20000 ? 500 : 0, FALSE))
            for (ULONG q = 0; q < n; q++) for (int k = 0; k < 2; k++) if ((void *)e[q].lpOverlapped == op[k]) { free(op[k]); op[k] = NULL; }
    }
    return 0;
}
static bool once(void) {
    csent = srecv = ssent = crecv = 0; stop = 0; waits = again = 0; total = 0;
    for (int i = 0; i < 20000; i++) total += 8 + i % 300;
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    int n = sizeof a; u_long on = 1; int one = 1;
    SOCKET l = WSASocketW(AF_INET, SOCK_STREAM, 0, NULL, 0, WSA_FLAG_OVERLAPPED);
    bind(l, (void *)&a, n); listen(l, 10); getsockname(l, (void *)&a, &n);
    cs = WSASocketW(AF_INET, SOCK_STREAM, 0, NULL, 0, WSA_FLAG_OVERLAPPED);
    if (how & CONNECT) {
        port w; port_init(&w);
        ioctlsocket(cs, FIONBIO, &on); ioctlsocket(l, FIONBIO, &on);
        connect(cs, (void *)&a, n); wait_for(&w, cs, true, "");
        while ((ss = accept(l, NULL, NULL)) == INVALID_SOCKET) wait_for(&w, l, false, "");
        SetHandleInformation((HANDLE)ss, HANDLE_FLAG_INHERIT, 0);
    } else { connect(cs, (void *)&a, n); ss = accept(l, NULL, NULL); }
    ioctlsocket(cs, FIONBIO, &on); ioctlsocket(ss, FIONBIO, &on);
    setsockopt(cs, IPPROTO_TCP, TCP_NODELAY, (char *)&one, 4); setsockopt(ss, IPPROTO_TCP, TCP_NODELAY, (char *)&one, 4);
    int nt = how & ONE ? 1 : 3;
    HANDLE t[3] = { CreateThread(0, 0, nt == 1 ? all : echo, 0, 0, 0), nt == 1 ? 0 : CreateThread(0, 0, reader, 0, 0, 0), nt == 1 ? 0 : CreateThread(0, 0, sender, 0, 0, 0) };
    LONG64 last = -1; int same = 0; DWORD t0 = GetTickCount(); bool ok = true;
    while (WaitForMultipleObjects(nt, t, TRUE, 100) == WAIT_TIMEOUT) {
        LONG64 now = csent + srecv + ssent + crecv;
        same = now == last ? same + 1 : 0; last = now;
        if (same < 30) continue;
        u_long c = 0, s = 0;
        ioctlsocket(cs, FIONREAD, &c); ioctlsocket(ss, FIONREAD, &s);
        printf("    stalled: client sent %lld, server got %lld, sent %lld, client got %lld of %lld; to read: server %lu, client %lu\n",
               csent, srecv, ssent, crecv, total, s, c);
        ok = false; stop = 1;
        WaitForMultipleObjects(nt, t, TRUE, 5000);
        break;
    }
    if (ok) printf("    ok %lu ms, %ld waits, %ld full\n", GetTickCount() - t0, waits, again);
    fflush(stdout);
    closesocket(cs); closesocket(ss); closesocket(l);
    return ok;
}
int main(int argc, char **argv) {
    int reps = argc > 1 ? atoi(argv[1]) : 6;
    WSADATA d; WSAStartup(0x202, &d);
    static const int modes[] = { SMALL, SKIP, SMALL | SKIP, LINES | SMALL, LINES | SKIP, LINES | SMALL | SKIP, LINES | SMALL | SKIP | ROTATE | CONNECT | TIMER };
    for (int m = 0; m < 7; m++) {
        how = modes[m];
        if (how & TIMER) timeBeginPeriod(1);
        printf("mode: %s%s%s%s%s%s%s\n", how & SMALL ? "small " : "", how & SKIP ? "skip " : "", how & ONE ? "one thread " : "", how & ROTATE ? "rotate " : "", how & LINES ? "lines " : "", how & CONNECT ? "connect " : "", how & TIMER ? "timer " : "");
        int bad = 0;
        for (int i = 0; i < reps && bad < 2; i++) bad += !once();
        if (how & TIMER) timeEndPeriod(1);
    }
    return 0;
}
