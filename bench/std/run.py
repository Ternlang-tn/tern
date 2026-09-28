#!/usr/bin/env python3
"""bench/std: standard-library benchmarks, Tern vs Go vs Rust (one thread unless noted).

    python3 bench/std/run.py [crypto tlsclient pg ...]

pg needs a PostgreSQL server with a `world` table (see pg_setup.sql): $TERN_PG_URL, default
postgres://postgres:tern@127.0.0.1:55432/postgres.

Builds tern/NAME.tn, go/NAME.go and rust/src/bin/NAME.rs, runs each program RUNS times
(interleaved, so load from other processes hits all three alike) and keeps the best value
of every metric. Each program prints lines "metric value [checksum]"; metrics ending in
_MBps / _rps are higher-is-better, the rest (times) lower-is-better."""
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
OUT = os.path.join(HERE, 'bin')
RUNS = int(os.environ.get('RUNS', '5'))
UNITS = {'_MBps': 'MB/s', '_rps': 'req/s', '_ns': 'ns/op', '_us': 'us/op', '_ms': 'ms/op'}


def build(name):
    os.makedirs(OUT, exist_ok=True)
    exe = {}
    subprocess.run([sys.executable, os.path.join(ROOT, 'ternc.py'), 'build', os.path.join(HERE, 'tern', name + '.tn'),
                    '-o', os.path.join(OUT, name + '_tern')], check=True)
    exe['tern'] = [os.path.join(OUT, name + '_tern')]
    if os.path.exists(os.path.join(HERE, 'go', name + '.go')):
        subprocess.run(['go', 'build', '-o', os.path.join(OUT, name + '_go'), name + '.go'], cwd=os.path.join(HERE, 'go'), check=True)
        exe['go'] = [os.path.join(OUT, name + '_go')]
    if os.path.exists(os.path.join(HERE, 'rust', 'src', 'bin', name + '.rs')):
        env = dict(os.environ, RUSTFLAGS='-C target-cpu=native')
        subprocess.run(['cargo', 'build', '--release', '-q', '--bin', name], cwd=os.path.join(HERE, 'rust'), env=env, check=True)
        exe['rust'] = [os.path.join(HERE, 'rust', 'target', 'release', name)]
    return exe


# benchmarks that need a server: (build command, run command with {port}); clients get the
# port as their argument and run with one thread (TERN_ASYNC_THREADS=1, GOMAXPROCS=1)
SERVERS = {'tlsclient': (['go', 'build', '-o', os.path.join(OUT, 'tlsserver_go'), 'tlsserver.go'],
                         [os.path.join(OUT, 'tlsserver_go'), '{port}'])}
ONE_THREAD = {'TERN_ASYNC_THREADS': '1', 'GOMAXPROCS': '1'}


def better(metric, a, b):
    hi = metric.endswith('_MBps') or metric.endswith('_rps')
    return a if (a > b) == hi else b


def scale(metric, v):
    """Programs print tenths of a millisecond as *_ms (x10) to keep integers."""
    return v / 10 if metric.endswith('_ms') else v


def main():
    names = sys.argv[1:] or ['crypto']
    for name in names:
        exe = build(name)
        server, args, env = None, [], dict(os.environ)
        if name in SERVERS:
            subprocess.run(SERVERS[name][0], cwd=os.path.join(HERE, 'go'), check=True)
            port = '18443'
            server = subprocess.Popen([a.format(port=port) for a in SERVERS[name][1]], cwd=os.path.join(HERE, 'go'))
            time.sleep(1)
            args, env = [port], dict(os.environ, **ONE_THREAD)
        if name == 'pg':
            args = [os.environ.get('TERN_PG_URL', 'postgres://postgres:tern@127.0.0.1:55432/postgres')]
            env = dict(os.environ, **ONE_THREAD)
        best = {}
        for _ in range(RUNS):
            for lang, cmd in exe.items():
                r = subprocess.run(cmd + args, capture_output=True, text=True, check=True, env=env,
                                   cwd=os.path.join(HERE, 'go'))
                for line in r.stdout.splitlines():
                    parts = line.split()
                    if len(parts) >= 2 and parts[1].lstrip('-').isdigit():
                        m, v = parts[0], int(parts[1])
                        key = (m, lang)
                        best[key] = better(m, v, best[key]) if key in best else v
        if server:
            server.kill()
        metrics = sorted({m for m, _ in best}, key=lambda m: [k for k, _ in best].index(m))
        langs = list(exe)
        print(f"\n{name} (best of {RUNS})\n")
        print('| metric | ' + ' | '.join(langs) + ' |')
        print('|---|' + '---|' * len(langs))
        for m in metrics:
            unit = next((u for s, u in UNITS.items() if m.endswith(s)), '')
            cells = [f"{scale(m, best[(m, l)]):g} {unit}" if (m, l) in best else '-' for l in langs]
            print(f"| {m.rsplit('_', 1)[0]} | " + ' | '.join(cells) + ' |')


if __name__ == '__main__':
    main()
