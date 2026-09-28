#!/usr/bin/env python3
"""Latency under load (wrk2-style, open loop): Tern web vs Rust axum vs Go net/http, 1 server thread.

For each server: measure its max throughput on GET /json (closed loop, as in run.py), then
offer a constant request rate of 50%, 80%, 100% and 120% of that max (`bin_load -rate`) and
report the rate achieved and p50 / p99 / p99.9 latency, counted from when each request was due
(so queueing behind a slow response shows up). A second table offers every server the same
absolute rates (a fraction of the slowest server's max), which compares them at equal load.
Servers are interleaved round by round; each cell is the median of ROUNDS runs.

    python3 bench/web2/latency.py [--no-build]   env: ROUNDS (3), DUR (10s), CONNS (128), LOADPROCS (8)
"""
import os
import re
import statistics
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import run as web2                                   # noqa: E402  (build() and the server table)

ROUNDS = int(os.environ.get('ROUNDS', '3'))
DUR = os.environ.get('DUR', '10s')
CONNS = os.environ.get('CONNS', '128')
LOADPROCS = os.environ.get('LOADPROCS', '8')
PATH = '/json'
LOADS = [0.5, 0.8, 1.0, 1.2]
COMMON = [0.5, 0.9]                                  # x the slowest server's max, offered to all
SERVERS = [
    ('Tern web', ['./bin_tern_server'], 8093, {'TERN_ASYNC_THREADS': '1'}),
    ('Rust axum', ['./rust/target/release/server'], 8094, {'THREADS': '1'}),
    ('Go net/http', ['./bin_go_server'], 8095, {'GOMAXPROCS': '1'}),
]


def load(port, args, dur):
    cmd = ['./bin_load', '-addr', f'127.0.0.1:{port}', '-c', CONNS, '-d', dur, '-paths', PATH] + args
    r = subprocess.run(cmd, cwd=HERE, capture_output=True, text=True, timeout=300,
                       env=dict(os.environ, GOMAXPROCS=LOADPROCS, GOGC='off'))   # no GC pauses in the generator
    return r.stdout.strip() if r.returncode == 0 else ''


def us(s):
    m = re.match(r'([\d.]+)(ns|µs|ms|s)$', s)
    if not m:
        return None
    return float(m.group(1)) * {'ns': 0.001, 'µs': 1, 'ms': 1000, 's': 1e6}[m.group(2)]


def parse(out):
    """'<rate> req/s target T p50 d p99 d p99.9 d max d' -> (rate, p50, p99, p999) in µs"""
    m = re.match(r'(\d+) req/s', out)
    ps = [us(x) for x in re.findall(r'p(?:50|99|99\.9) (\S+)', out)]
    if not m or len(ps) != 3 or None in ps:
        return None
    return (int(m.group(1)), *ps)


def fmt(v):
    return f"{v:.0f}µs" if v < 1000 else f"{v / 1000:.2f}ms" if v < 1e6 else f"{v / 1e6:.2f}s"


def start(cmd, port, env):
    p = subprocess.Popen(cmd, cwd=HERE, env=dict(os.environ, PORT=str(port), **env),
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(0.8)
    return p


def main():
    if '--no-build' not in sys.argv:
        print('building...', flush=True)
        web2.build()
    loads = [os.getloadavg()[0]]
    # 1. max throughput, closed loop (3 runs each, interleaved; take the median)
    maxes = {n: [] for n, *_ in SERVERS}
    for _ in range(3):
        for name, cmd, port, env in SERVERS:
            p = start(cmd, port, env)
            load(port, [], '2s')                     # warm-up
            maxes[name].append(web2.rate(load(port, [], '5s')))
            p.kill()
            p.wait()
    mx = {n: statistics.median(v) for n, v in maxes.items()}
    print('max throughput (closed loop):', {n: f"{v:,.0f}" for n, v in mx.items()}, flush=True)
    slowest = min(mx.values())
    # 2. open loop: each server's own percentages, then common absolute rates
    plan = [(f"{int(f * 100)}%", {n: f * mx[n] for n in mx}) for f in LOADS]
    plan += [(f"{r:,.0f} req/s", {n: r for n in mx}) for r in (f * slowest for f in COMMON)]
    res = {}
    for rnd in range(ROUNDS):
        for name, cmd, port, env in SERVERS:
            p = start(cmd, port, env)
            load(port, [], '2s')
            for label, rates in plan:
                loads.append(os.getloadavg()[0])
                out = load(port, ['-rate', f"{rates[name]:.0f}"], DUR)
                res.setdefault((name, label), []).append(parse(out))
                print(f"round {rnd + 1} {name:12} {label:12} {out}", flush=True)
                time.sleep(0.5)                      # let a backlog from an overload run drain
            p.kill()
            p.wait()

    def cell(name, label):
        rs = [r for r in res[(name, label)] if r]
        if not rs:
            return 'failed'
        med = [statistics.median(r[i] for r in rs) for i in range(4)]
        return f"{med[0]:,.0f} | {fmt(med[1])} | {fmt(med[2])} | {fmt(med[3])}"

    print(f"\nGET {PATH}, 1 server thread, {CONNS} connections, {DUR} per run, median of {ROUNDS} "
          f"interleaved rounds. Load average during the runs: min {min(loads):.0f}, median "
          f"{statistics.median(loads):.0f}, max {max(loads):.0f} ({os.cpu_count()} cores, shared).\n")
    print("Max throughput (closed loop, median of 3): " +
          ", ".join(f"{n} {v:,.0f} req/s" for n, v in mx.items()) + "\n")
    for title, labels in (("Offered load as a fraction of each server's own max", [l for l, _ in plan[:len(LOADS)]]),
                          ("Same offered load for all three", [l for l, _ in plan[len(LOADS):]])):
        print(f"### {title}\n")
        print("| server | offered | achieved req/s | p50 | p99 | p99.9 |")
        print("|---|---:|---:|---:|---:|---:|")
        for label in labels:
            rates = dict(plan)[label]
            for name, *_ in SERVERS:
                offered = label if label.endswith('req/s') else f"{label} ({rates[name]:,.0f})"
                print(f"| {name} | {offered} | {cell(name, label)} |")
        print()


if __name__ == '__main__':
    main()
