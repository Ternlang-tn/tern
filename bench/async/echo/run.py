#!/usr/bin/env python3
"""TCP echo server: Tern (a task per connection) vs Rust tokio vs Go (a goroutine per
connection). One load generator (Go) drives each server in turn: CONNS connections, each
sending a SIZE-byte message and waiting for its echo, for DUR seconds. The server is
limited to THREADS worker threads, so it's the bottleneck (the load generator gets the
rest of the machine). Reports round trips per second, p99 latency, and server RSS; runs
interleaved, RUNS times.

    python3 bench/async/echo/run.py
    THREADS=2 CONNS=512 SIZE=4096 python3 bench/async/echo/run.py
"""
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
THREADS = os.environ.get('THREADS', '2')
CONNS = os.environ.get('CONNS', '256')
SIZE = os.environ.get('SIZE', '64')
DUR = os.environ.get('DUR', '4s')
RUNS = int(os.environ.get('RUNS', '3'))

SERVERS = [
    ('Tern', [os.path.join(HERE, 'bin_tern')], 9100, {'TERN_ASYNC_THREADS': THREADS}),
    ('Rust tokio', [os.path.join(HERE, 'rust', 'target', 'release', 'echo')], 9102, {'TOKIO_WORKER_THREADS': THREADS}),
    ('Go', [os.path.join(HERE, 'bin_go')], 9101, {'GOMAXPROCS': THREADS}),
]


def build():
    subprocess.run([sys.executable, os.path.join(HERE, '..', '..', '..', 'ternc.py'), 'build',
                    os.path.join(HERE, 'tern', 'echo.tn'), '-o', os.path.join(HERE, 'bin_tern')], check=True)
    subprocess.run(['go', 'build', '-o', '../bin_go', '.'], cwd=os.path.join(HERE, 'go'), check=True)
    subprocess.run(['go', 'build', '-o', '../bin_load', '.'], cwd=os.path.join(HERE, 'load'), check=True)
    subprocess.run(['cargo', 'build', '--release', '--offline', '-q'], cwd=os.path.join(HERE, 'rust'), check=True)


def rss_mb(pid):
    out = subprocess.run(['ps', '-o', 'rss=', '-p', str(pid)], capture_output=True, text=True).stdout.strip()
    return int(out) / 1024 if out else 0


def cpu_s(pid):
    """user + system CPU seconds the process has used so far"""
    out = subprocess.run(['ps', '-o', 'time=', '-p', str(pid)], capture_output=True, text=True).stdout.strip()
    if not out:
        return 0.0
    parts = out.replace('-', ':').split(':')
    secs = 0.0
    for p in parts:
        secs = secs * 60 + float(p)
    return secs


def main():
    if '--no-build' not in sys.argv:
        build()
    res = {name: [] for name, *_ in SERVERS}
    for _ in range(RUNS):
        for name, cmd, port, env in SERVERS:
            p = subprocess.Popen(cmd, env=dict(os.environ, PORT=str(port), **env),
                                 stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            time.sleep(0.4)
            try:
                out = subprocess.run([os.path.join(HERE, 'bin_load'), '-addr', f'127.0.0.1:{port}', '-c', CONNS,
                                      '-size', SIZE, '-d', DUR], capture_output=True, text=True, timeout=120).stdout.split()
                rss = rss_mb(p.pid)
                cpu = cpu_s(p.pid)
            finally:
                p.kill()
                p.wait()
            dur = float(DUR.rstrip('s'))
            res[name].append((float(out[0]), int(out[1]), rss, cpu / max(float(out[0]) * dur, 1) * 1e6))
    load = os.getloadavg()[0]
    print(f"## TCP echo: {CONNS} connections, {SIZE}-byte messages, server on {THREADS} threads "
          f"(best of {RUNS}, interleaved; load average {load:.1f})\n")
    print("| | round trips/s | p99 latency | server CPU per round trip | server RSS |")
    print("|---|---:|---:|---:|---:|")
    best = max(max(r[0] for r in rs) for rs in res.values())
    for name, rs in res.items():
        top = max(rs, key=lambda r: r[0])
        mark = '**' if top[0] == best else ''
        cpu = min(r[3] for r in rs)
        print(f"| {name} | {mark}{top[0] / 1000:.0f}k{mark} | {top[1]} us | {cpu:.2f} us | {max(r[2] for r in rs):.1f} MB |")


if __name__ == '__main__':
    main()
