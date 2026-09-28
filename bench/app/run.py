#!/usr/bin/env python3
"""App benchmark (TechEmpower-style: JSON, 1 DB row, 20 DB rows from SQLite) in
Tern, Go (net/http + database/sql + mattn/go-sqlite3), and Rust (axum + rusqlite).
Each server gets 8 threads; the load generator gets 6 cores, 128 keep-alive
connections, 5 seconds per route. Reports req/s, p99 latency, RAM, binary size."""
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
THREADS = os.environ.get('THREADS', '8')
DUR = os.environ.get('DUR', '5s')
ROUTES = [('json', '/json'), ('db', '/db'), ('queries?n=20', '/queries?n=20')]


def build():
    tern = os.path.join(HERE, '..', '..', 'bin', 'tern')     # built by ./install.sh
    subprocess.run([tern, 'build', os.path.join(HERE, 'tern', 'app.tn'),
                    '-o', os.path.join(HERE, 'bin_tern_app')], check=True)
    subprocess.run(['go', 'build', '-o', '../bin_go_app', '.'], cwd=os.path.join(HERE, 'go'), check=True)
    subprocess.run(['cargo', 'build', '--release', '-q'], cwd=os.path.join(HERE, 'rust'), check=True,
                   env=dict(os.environ, RUSTFLAGS='-C target-cpu=native'))


SERVERS = [
    ('Tern', ['./bin_tern_app'], 8093, {'TERN_HTTP_THREADS': THREADS}),
    ('Go', ['./bin_go_app'], 8094, {'GOMAXPROCS': THREADS}),
    ('Rust axum', ['./rust/target/release/appbench'], 8095, {'THREADS': THREADS}),
    ('Rust axum + manual transaction', ['./rust/target/release/appbench'], 8096, {'THREADS': THREADS, 'TX': '1', 'PORT': '8096'}),
]


def rss_mb(pid):
    out = subprocess.run(['ps', '-o', 'rss=', '-p', str(pid)], capture_output=True, text=True).stdout.strip()
    return int(out) / 1024 if out else 0


def main():
    if '--no-build' not in sys.argv:
        print('building...', flush=True)
        build()
    results = {}
    for name, cmd, port, env in SERVERS:
        p = subprocess.Popen(cmd, cwd=HERE, env=dict(os.environ, **env),
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(0.7)
        idle = rss_mb(p.pid)
        peak = idle
        for label, paths in ROUTES:
            load = ['../web/bin_load', '-addr', f'127.0.0.1:{port}', '-paths', paths, '-c', '128']
            subprocess.run(load + ['-d', '1s'], cwd=HERE, capture_output=True, env=dict(os.environ, GOMAXPROCS=os.environ.get('LOADPROCS', '6')))
            out = subprocess.run(load + ['-d', DUR], cwd=HERE, capture_output=True, text=True,
                                 env=dict(os.environ, GOMAXPROCS=os.environ.get('LOADPROCS', '6'))).stdout.strip()
            peak = max(peak, rss_mb(p.pid))
            results[(name, label)] = out
        p.kill()
        p.wait()
        size = os.path.getsize(os.path.join(HERE, cmd[0])) / 1024
        results[(name, 'mem')] = (idle, peak, size)
    print(f"\n| server | {' | '.join(l for l, _ in ROUTES)} | idle RAM | RAM under load | binary |")
    print('|---|' + '---:|' * (len(ROUTES) + 3))
    for name, *_ in SERVERS:
        cells = []
        for label, _ in ROUTES:
            parts = results[(name, label)].split()
            cells.append(f"{int(parts[0]):,} req/s (p99 {parts[5]})" if parts else 'failed')
        idle, peak, size = results[(name, 'mem')]
        sz = f"{size:.0f} KB" if size < 1024 else f"{size / 1024:.1f} MB"
        print(f"| {name} | {' | '.join(cells)} | {idle:.1f} MB | {peak:.1f} MB | {sz} |")


if __name__ == '__main__':
    main()
