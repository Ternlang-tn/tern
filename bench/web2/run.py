#!/usr/bin/env python3
"""bench/web2: the same app in Tern (std/web.tn), Rust (axum 0.8 + tokio) and Go (net/http).

Scenarios (bench/web2/load, a Go load generator):
  plaintext, json, users/{id} (path param + JSON), middleware (logging + CORS + request id),
  POST /echo (JSON decode + encode), WebSocket echo, SSE fan-out (50 subscribers, one
  publisher), and HTTP client throughput (each language's client against one fixed server).

Servers are interleaved round by round (the machine is shared); we report the best and the
median of ROUNDS runs, the median p99, RSS (idle and peak under load) and binary size.

    python3 bench/web2/run.py [--no-build]     env: THREADS (server threads, 4), LOADPROCS (8),
                                                    ROUNDS (3), DUR (3s), CONNS (128)
"""
import os
import re
import statistics
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
THREADS = os.environ.get('THREADS', '4')
LOADPROCS = os.environ.get('LOADPROCS', '8')
ROUNDS = int(os.environ.get('ROUNDS', '3'))
DUR = os.environ.get('DUR', '3s')
CONNS = os.environ.get('CONNS', '128')
BODY = '{"id":3,"name":"user 3","email":"user3@example.com","tags":["member","group3"]}'
USERS = ','.join(f"/users/{i}" for i in range(0, 1000, 7))

SCENARIOS = [
    ('plaintext', ['-paths', '/plaintext']),
    ('json', ['-paths', '/json']),
    ('users/{id}', ['-paths', USERS]),
    ('middleware', ['-paths', '/mw/plaintext']),
    ('POST /echo', ['-paths', '/echo', '-body', BODY]),
    ('ws echo', ['-mode', 'ws', '-size', '64']),
    ('sse fan-out', ['-mode', 'sse', '-c', '50', '-n', '50000']),
]

SERVERS = [
    ('Tern web', ['./bin_tern_server'], 8093, {'TERN_ASYNC_THREADS': THREADS}),
    ('Rust axum', ['./rust/target/release/server'], 8094, {'THREADS': THREADS}),
    ('Go net/http', ['./bin_go_server'], 8095, {'GOMAXPROCS': THREADS}),
]

CLIENTS = [
    ('Tern web.get', ['./bin_tern_client'], {'TERN_ASYNC_THREADS': THREADS}),
    ('Rust reqwest', ['./rust/target/release/client'], {'THREADS': THREADS}),
    ('Go net/http', ['./bin_go_client'], {'GOMAXPROCS': THREADS}),
]


def build():
    tern = os.path.join(ROOT, 'bin', 'tern')     # built by ./install.sh
    for src, out in (('server.tn', 'bin_tern_server'), ('client.tn', 'bin_tern_client')):
        subprocess.run([tern, 'build', os.path.join(HERE, 'tern', src), '-o', os.path.join(HERE, out)], check=True)
    env = dict(os.environ, GOFLAGS='-mod=mod', GOPROXY='off')
    subprocess.run(['go', 'build', '-o', '../bin_go_server', './server'], cwd=os.path.join(HERE, 'go'), check=True, env=env)
    subprocess.run(['go', 'build', '-o', '../bin_go_client', './client'], cwd=os.path.join(HERE, 'go'), check=True, env=env)
    subprocess.run(['go', 'build', '-o', '../bin_load', '.'], cwd=os.path.join(HERE, 'load'), check=True)
    subprocess.run(['cargo', 'build', '--release', '-q'], cwd=os.path.join(HERE, 'rust'), check=True)


def rss_mb(pid):
    out = subprocess.run(['ps', '-o', 'rss=', '-p', str(pid)], capture_output=True, text=True).stdout.strip()
    return int(out) / 1024 if out else 0


def cpu_s(pid):
    """user + system CPU seconds used so far by a process"""
    if os.path.exists(f'/proc/{pid}/stat'):         # Linux: ps's cputime only has whole seconds
        with open(f'/proc/{pid}/stat') as fh:
            f = fh.read().rsplit(')', 1)[1].split()
        return (int(f[11]) + int(f[12])) / os.sysconf('SC_CLK_TCK')
    out = subprocess.run(['ps', '-o', 'cputime=', '-p', str(pid)], capture_output=True, text=True).stdout.strip()
    if not out:
        return 0.0
    parts = [float(x) for x in out.replace('-', ':').split(':')]
    t = 0.0
    for x in parts:
        t = t * 60 + x
    return t


def loadavg():
    return os.getloadavg()[0]


def rate(out):
    m = re.match(r'(\d+) ', out or '')
    return int(m.group(1)) if m else 0


def p99(out):
    m = re.search(r'p99 (\S+)', out or '')
    return m.group(1) if m else '-'


def load(port, args):
    cmd = ['./bin_load', '-addr', f'127.0.0.1:{port}', '-c', CONNS, '-d', DUR] + args
    env = dict(os.environ, GOMAXPROCS=LOADPROCS)
    try:
        r = subprocess.run(cmd, cwd=HERE, capture_output=True, text=True, env=env, timeout=120)
    except subprocess.TimeoutExpired:           # (e.g. a server that lost events: the loader waits forever)
        return ''
    return r.stdout.strip() if r.returncode == 0 else ''


def med_dur(xs):
    """median of durations like 812.5µs / 1.2ms"""
    def us(s):
        m = re.match(r'([\d.]+)(µs|ms|s|ns)', s)
        if not m:
            return None
        return float(m.group(1)) * {'ns': 0.001, 'µs': 1, 'ms': 1000, 's': 1e6}[m.group(2)]
    vals = [v for v in (us(x) for x in xs) if v is not None]
    if not vals:
        return '-'
    v = statistics.median(vals)
    return f"{v:.0f}µs" if v < 1000 else f"{v / 1000:.2f}ms"


def main():
    if '--no-build' not in sys.argv:
        print('building...', flush=True)
        build()
    res = {}          # (server, scenario) -> [outputs]
    mem = {}
    cpu = {}          # (server, scenario) -> [CPU µs per request]
    loads = []
    for rnd in range(ROUNDS):
        for name, cmd, port, env in SERVERS:
            p = subprocess.Popen(cmd, cwd=HERE, env=dict(os.environ, PORT=str(port), **env),
                                 stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            time.sleep(0.8)
            idle = rss_mb(p.pid)
            peak = idle
            for label, args in SCENARIOS:
                loads.append(loadavg())
                if not label.startswith('sse'):
                    load(port, args[:] + [])
                c0 = cpu_s(p.pid)
                out = load(port, args)
                used = cpu_s(p.pid) - c0
                peak = max(peak, rss_mb(p.pid))
                res.setdefault((name, label), []).append(out)
                if not label.startswith('sse') and rate(out):
                    n = rate(out) * float(DUR.rstrip('s'))
                    cpu.setdefault((name, label), []).append(used * 1e6 / n)
                print(f"round {rnd + 1} {name:12} {label:12} {out}  cpu {used:.2f}s", flush=True)
            p.kill()
            p.wait()
            size = os.path.getsize(os.path.join(HERE, cmd[0])) / 1024
            old = mem.get(name, (idle, 0, size))
            mem[name] = (min(old[0], idle), max(old[1], peak), size)
        # the HTTP clients, against the Rust server on its own cores
        target = subprocess.Popen(['./rust/target/release/server'], cwd=HERE, env=dict(os.environ, PORT='8096', THREADS='6'),
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(0.8)
        for name, cmd, env in CLIENTS:
            loads.append(loadavg())
            linux = sys.platform.startswith('linux')        # GNU time -v vs BSD time -l
            r = subprocess.run(['/usr/bin/time', '-v' if linux else '-l'] + cmd +
                               ['http://127.0.0.1:8096/plaintext', '64', DUR.rstrip('s')],
                               cwd=HERE, capture_output=True, text=True, env=dict(os.environ, **env))
            if linux:
                m = re.search(r'Maximum resident set size \(kbytes\): (\d+)', r.stderr)
                rss = int(m.group(1)) / 1024 if m else 0
                u = re.search(r'User time \(seconds\): ([\d.]+)', r.stderr)
                sy = re.search(r'System time \(seconds\): ([\d.]+)', r.stderr)
                cpu_used = float(u.group(1)) + float(sy.group(1)) if u and sy else 0
            else:
                m = re.search(r'(\d+)\s+maximum resident set size', r.stderr)
                rss = int(m.group(1)) / 1048576 if m else 0
                t = re.search(r'([\d.]+) real\s+([\d.]+) user\s+([\d.]+) sys', r.stderr)
                cpu_used = float(t.group(2)) + float(t.group(3)) if t else 0
            out = r.stdout.strip()
            reqs = rate(out) * float(DUR.rstrip('s'))
            us = cpu_used * 1e6 / reqs if reqs else 0
            res.setdefault((name, 'client'), []).append((rate(out), rss, us))
            print(f"round {rnd + 1} {name:12} client       {out}  max RSS {rss:.1f} MB  cpu {us:.1f}us/req", flush=True)
        target.kill()
        target.wait()

    lines = [f"Server threads: {THREADS}; load generator: {LOADPROCS} procs, {CONNS} connections, {DUR} per run, "
             f"{ROUNDS} interleaved rounds. Load average during the runs: min {min(loads):.0f}, "
             f"median {statistics.median(loads):.0f}, max {max(loads):.0f} ({os.cpu_count()}-core machine, shared).", '',
             "Each cell: best / median (median p99). Higher is better.", '',
             '| scenario | ' + ' | '.join(n for n, *_ in SERVERS) + ' |',
             '|---|' + '---:|' * len(SERVERS)]
    for label, _ in SCENARIOS:
        cells = []
        best_med = max(statistics.median([rate(o) for o in res[(n, label)]]) for n, *_ in SERVERS)
        for name, *_ in SERVERS:
            outs = res[(name, label)]
            rates = [rate(o) for o in outs]
            unit = 'events/s' if label.startswith('sse') else 'msg/s' if label.startswith('ws') else 'req/s'
            med = statistics.median(rates)
            cell = f"{max(rates):,} / {med:,.0f} {unit}"
            if not label.startswith('sse'):
                cell += f" ({med_dur([p99(o) for o in outs])})"
            if med == best_med:
                cell = f"**{cell}**"
            if 0 in rates:
                cell += f" [{rates.count(0)} failed]"
            cells.append(cell)
        lines.append(f"| {label} | " + ' | '.join(cells) + ' |')
    lines += ['', 'Server CPU time per request (user + system, median µs; lower is better). This is the efficiency '
              'measure when the load generator, not the server, is the limit.', '',
              '| scenario | ' + ' | '.join(n for n, *_ in SERVERS) + ' |', '|---|' + '---:|' * len(SERVERS)]
    for label, _ in SCENARIOS:
        if label.startswith('sse'):
            continue
        vals = [statistics.median(cpu[(n, label)]) if cpu.get((n, label)) else 0 for n, *_ in SERVERS]
        best = min(v for v in vals if v) if any(vals) else 0
        lines.append(f"| {label} | " + ' | '.join((f"**{v:.1f}**" if v == best else f"{v:.1f}") for v in vals) + ' |')
    lines += ['', '| server | idle RSS | peak RSS under load | binary |', '|---|---:|---:|---:|']
    for name, *_ in SERVERS:
        idle, peak, size = mem[name]
        sz = f"{size:.0f} KB" if size < 1024 else f"{size / 1024:.1f} MB"
        lines.append(f"| {name} | {idle:.1f} MB | {peak:.1f} MB | {sz} |")
    lines += ['', 'HTTP client: 64 concurrent tasks/goroutines, keep-alive pool, GET /plaintext on the Rust '
              f'server (6 threads); client runtimes on {THREADS} threads.', '',
              '| client | best / median | CPU per request (median) | max RSS |', '|---|---:|---:|---:|']
    for name, *_ in CLIENTS:
        rs = res[(name, 'client')]
        rates = [r for r, _, _ in rs]
        lines.append(f"| {name} | {max(rates):,} / {statistics.median(rates):,.0f} req/s | "
                     f"{statistics.median([u for _, _, u in rs]):.1f} µs | {max(m for _, m, _ in rs):.1f} MB |")
    text = '\n'.join(lines)
    print('\n' + text)
    with open(os.path.join(HERE, 'last_run.md'), 'w') as fh:
        fh.write(text + '\n')


if __name__ == '__main__':
    main()
