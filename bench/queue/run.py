#!/usr/bin/env python3
"""Message queue brokers: ternq (Tern) vs rustq (Rust + tokio) vs goq (Go).

All three implement the same design, protocol, and log format (examples/queue/README.md).
The load generator (load/, Go) drives each broker over TCP on this machine. Brokers
run interleaved (Tern, Rust, Go, Tern, ...) so background load hits all three alike;
each scenario reports the best and median of RUNS runs, plus the broker's peak RSS.

    python3 bench/queue/run.py                 # everything
    python3 bench/queue/run.py pub8 e2e        # some scenarios
    RUNS=3 python3 bench/queue/run.py
"""
import os
import re
import signal
import shutil
import socket
import statistics
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, '..', '..')
BIN = os.path.join(HERE, 'bin')
RUNS = int(os.environ.get('RUNS', '5'))
PORT = 0
IMPLS = [('Tern', 'ternq'), ('Rust tokio', 'rustq'), ('Go', 'goq')]

# name: (description, broker flags, qload flags, metric)
SCENARIOS = {
    'pub1': ('publish, 1 producer, fsync per batch', ['--sync', 'batch'],
             ['-mode', 'pub', '-producers', '1', '-n', '200000'], 'rate'),
    'pub8': ('publish, 8 producers, fsync per batch', ['--sync', 'batch'],
             ['-mode', 'pub', '-producers', '8', '-n', '800000'], 'rate'),
    'pub64': ('publish, 64 producers, fsync per batch', ['--sync', 'batch'],
              ['-mode', 'pub', '-producers', '64', '-n', '1280000', '-window', '64'], 'rate'),
    'pub1-nosync': ('publish, 1 producer, no fsync', ['--sync', 'none'],
                    ['-mode', 'pub', '-producers', '1', '-n', '200000'], 'rate'),
    'pub8-nosync': ('publish, 8 producers, no fsync', ['--sync', 'none'],
                    ['-mode', 'pub', '-producers', '8', '-n', '800000'], 'rate'),
    'pub64-nosync': ('publish, 64 producers, no fsync', ['--sync', 'none'],
                     ['-mode', 'pub', '-producers', '64', '-n', '1280000', '-window', '64'], 'rate'),
    'pub8-4q': ('publish, 8 producers over 4 queues, fsync per batch', ['--sync', 'batch'],
                ['-mode', 'pub', '-producers', '8', '-n', '1600000', '-queues', '4'], 'rate'),
    'batch8': ('batch publish (100 per frame), 8 producers, fsync per batch', ['--sync', 'batch'],
               ['-mode', 'pub', '-producers', '8', '-n', '4000000', '-batch', '100', '-window', '16'], 'rate'),
    'e2e': ('publish -> consume -> ack, 8 producers + 8 consumers, fsync per batch', ['--sync', 'batch'],
            ['-mode', 'e2e', '-producers', '8', '-consumers', '8', '-n', '800000', '-prefetch', '256'], 'rate'),
    'lat': ('latency at 20k msg/s, publish -> delivery, fsync per batch', ['--sync', 'batch'],
            ['-mode', 'lat', '-rate', '20000', '-seconds', '5'], 'lat'),
    'recovery': ('restart after a crash (kill -9) with 1M unconsumed 100-byte messages', ['--sync', 'batch'],
                 None, 'recovery'),
}


class Failed(Exception):
    pass


def sh(cmd, cwd=None):
    r = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)
    if r.returncode != 0:
        raise Failed(f"failed: {' '.join(cmd)}\n{r.stdout}{r.stderr}")
    return r.stdout


def build():
    os.makedirs(BIN, exist_ok=True)
    sh([os.path.join(ROOT, 'bin', 'tern'), 'build', os.path.join(ROOT, 'examples', 'queue', 'ternq.tn'),
        '-o', os.path.join(BIN, 'ternq')])
    sh(['go', 'build', '-o', os.path.join(BIN, 'goq'), '.'], cwd=os.path.join(HERE, 'go'))
    sh(['go', 'build', '-o', os.path.join(BIN, 'qload'), '.'], cwd=os.path.join(HERE, 'load'))
    sh([os.path.join(ROOT, 'bin', 'tern'), 'build', os.path.join(ROOT, 'examples', 'queue', 'qcheck.tn'),
        '-o', os.path.join(BIN, 'qcheck')])
    sh(['cargo', 'build', '--release', '--offline', '-q'], cwd=os.path.join(HERE, 'rust'))
    if os.path.exists(os.path.join(BIN, 'rqcheck')):
        os.remove(os.path.join(BIN, 'rqcheck'))
    shutil.copy(os.path.join(HERE, 'rust', 'target', 'release', 'rqcheck'), os.path.join(BIN, 'rqcheck'))
    dst = os.path.join(BIN, 'rustq')
    if os.path.exists(dst):
        os.remove(dst)          # (overwriting a signed binary in place gets it killed on macOS)
    shutil.copy(os.path.join(HERE, 'rust', 'target', 'release', 'rustq'), dst)


def qload(*args):
    out = sh([os.path.join(BIN, 'qload'), '-addr', f'127.0.0.1:{PORT}'] + list(args))
    return dict(kv.split('=') for kv in out.split())


def free_port():
    s = socket.socket()
    s.bind(('127.0.0.1', 0))
    port = s.getsockname()[1]
    s.close()
    return port


class Broker:
    def __init__(self, binary, flags, data=None):
        global PORT
        PORT = free_port()      # a fresh port every time: no chance of reaching an older broker
        self.data = data or tempfile.mkdtemp(prefix='qbench-')
        self.p = subprocess.Popen(['/usr/bin/time', '-l', os.path.join(BIN, binary), '--port', str(PORT),
                                   '--data', self.data] + flags,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                                  start_new_session=True)
        self.t0 = time.perf_counter()
        try:
            self.ready_ms = float(qload('-mode', 'ping')['ms'])
        except Failed:
            self.kill_all()     # never leave a broker behind (a stuck one burns a core)
            raise

    def kill_all(self):
        try:
            os.killpg(self.p.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        self.p.communicate()
        self.cleanup()

    def broker_pid(self):
        out = subprocess.run(['pgrep', '-P', str(self.p.pid)], capture_output=True, text=True).stdout.split()
        return int(out[0]) if out else None

    def stop(self, kill=False):
        if kill:
            pid = self.broker_pid()
            if pid:
                os.kill(pid, signal.SIGKILL)
        else:
            qload('-mode', 'stop')
        out, err = self.p.communicate(timeout=60)
        m = re.search(r'(\d+)\s+maximum resident set size', err)
        self.rss_mb = int(m.group(1)) / 1024 / 1024 if m else 0
        self.out = out
        return self.rss_mb

    def cleanup(self):
        shutil.rmtree(self.data, ignore_errors=True)


def run_scenario(name, binary):
    for attempt in range(3):
        try:
            return run_scenario_once(name, binary)
        except Failed as e:
            print(f"<!-- {binary} {name}: attempt {attempt + 1} failed: {str(e).strip()} -->", flush=True)
            time.sleep(1)
    raise SystemExit(f"{binary} {name}: failed 3 times")


def run_scenario_once(name, binary):
    desc, flags, args, metric = SCENARIOS[name]
    if metric == 'recovery':
        b = Broker(binary, flags)
        qload('-mode', 'fill', '-n', '1000000', '-batch', '1000', '-window', '8')
        b.stop(kill=True)
        b2 = Broker(binary, flags, data=b.data)
        ms = b2.ready_ms
        rss = b2.stop()
        b2.cleanup()
        return {'value': ms, 'rss': rss}
    b = Broker(binary, flags)
    try:
        r = qload(*args)
    except Failed as e:
        b.kill_all()
        raise Failed(str(e))
    rss = b.stop()
    b.cleanup()
    if metric == 'rate':
        return {'value': float(r['rate']), 'rss': rss}
    return {'value': float(r['p99_us']), 'p50': float(r['p50_us']), 'rss': rss}


CLIENTS = [('Tern (std/queue)', lambda port: [os.path.join(BIN, 'qcheck'), '127.0.0.1', str(port), '100000']),
           ('Rust (tokio)', lambda port: [os.path.join(BIN, 'rqcheck'), '127.0.0.1', str(port), '100000']),
           ('Go', lambda port: [os.path.join(BIN, 'qload'), '-addr', f'127.0.0.1:{port}', '-mode', 'check', '-n', '100000'])]


def client_matrix():
    """every client against every broker: 100k messages published, consumed, acked, checked"""
    print("## clients: each implementation's client against each broker (sanity check)\n")
    print("100k messages from 4 publishing tasks, consumed by 4 consumers in one group, every one acked; "
          "the client checks each message arrived. Time to publish all / to consume and ack all.\n")
    print("| client \\ broker | " + " | ".join(label for label, _ in IMPLS) + " |")
    print("|---|" + "---:|" * len(IMPLS))
    for cname, cmd in CLIENTS:
        cells = []
        for label, binary in IMPLS:
            b = Broker(binary, ['--sync', 'batch'])
            r = subprocess.run(cmd(PORT), capture_output=True, text=True, timeout=120)
            b.stop()
            b.cleanup()
            m = re.search(r'published (\d+)/(\d+) in (\d+) ms; consumed and acked all in (\d+) ms.*missing (\d+)', r.stdout)
            if r.returncode != 0 or not m or m.group(5) != '0':
                cells.append('FAILED')
            else:
                cells.append(f"ok: {m.group(3)} / {m.group(4)} ms")
        print(f"| {cname} | " + " | ".join(cells) + " |")
    print()


def fmt_rate(x):
    return f"{x / 1000:.0f}k/s"


def main():
    names = [a for a in sys.argv[1:] if a in SCENARIOS]
    if not names and 'clients' not in sys.argv:
        names = list(SCENARIOS)
    if '--no-build' not in sys.argv:
        build()
    if '--build-only' in sys.argv:
        return
    load0 = os.getloadavg()
    sizes = {label: os.path.getsize(os.path.join(BIN, b)) for label, b in IMPLS}
    print(f"# message queue brokers: best / median of {RUNS} runs, interleaved\n")
    print(f"load average at start: {load0[0]:.1f} {load0[1]:.1f} {load0[2]:.1f}; "
          f"{os.cpu_count()} cores; one machine (broker and load generator share it)\n")
    print("binary size: " + ", ".join(f"{label} {sizes[label] / 1024:.0f} KB" for label, _ in IMPLS) + "\n")
    if 'clients' in sys.argv or not [a for a in sys.argv[1:] if not a.startswith('--')]:
        client_matrix()
    for name in names:
        desc, _, _, metric = SCENARIOS[name]
        res = {label: [] for label, _ in IMPLS}
        for _ in range(RUNS):
            for label, binary in IMPLS:
                res[label].append(run_scenario(name, binary))
        print(f"## {name}: {desc}\n")
        if metric == 'rate':
            print("| | best | median | peak RSS (median) |")
            print("|---|---:|---:|---:|")
            for label, _ in IMPLS:
                v = [x['value'] for x in res[label]]
                print(f"| {label} | {fmt_rate(max(v))} | {fmt_rate(statistics.median(v))} | "
                      f"{statistics.median(x['rss'] for x in res[label]):.1f} MB |")
        elif metric == 'lat':
            print("| | p50 best | p50 median | p99 best | p99 median | peak RSS (median) |")
            print("|---|---:|---:|---:|---:|---:|")
            for label, _ in IMPLS:
                p50 = [x['p50'] for x in res[label]]
                p99 = [x['value'] for x in res[label]]
                print(f"| {label} | {min(p50):.0f} us | {statistics.median(p50):.0f} us | {min(p99):.0f} us | "
                      f"{statistics.median(p99):.0f} us | {statistics.median(x['rss'] for x in res[label]):.1f} MB |")
        else:
            print("| | best | median | peak RSS after recovery (median) |")
            print("|---|---:|---:|---:|")
            for label, _ in IMPLS:
                v = [x['value'] for x in res[label]]
                print(f"| {label} | {min(v):.0f} ms | {statistics.median(v):.0f} ms | "
                      f"{statistics.median(x['rss'] for x in res[label]):.1f} MB |")
        print(f"\n(load average now {os.getloadavg()[0]:.1f})\n", flush=True)


if __name__ == '__main__':
    main()
