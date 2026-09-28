#!/usr/bin/env python3
"""ternq under kill -9: does every acked message survive?

At-least-once means: every publish the broker acked must be delivered (at least once)
to every consumer group, whatever crashes in between. Three checks:

  kill9     one broker, SIGKILLed and restarted every 200-800 ms (30 times) while a producer
            publishes and a consumer group consumes and acks; then both groups drain.
  failover  a primary (--replicas 1) and a follower; the primary is SIGKILLed mid-run,
            the follower promotes itself, the producer (with both addresses) moves on.
            Also run with --replicas 0 to show what asynchronous replication can lose.
  fence     the primary is frozen (SIGSTOP) instead: the follower promotes; when the old
            primary thaws it must learn of the new epoch and stop, acking nothing more.

    python3 bench/queue/crash.py              # all of them
    python3 bench/queue/crash.py kill9 N=50000
"""
import os
import random
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, '..', '..')
BIN = os.path.join(HERE, 'bin')
N = int(next((a[2:] for a in sys.argv if a.startswith('N=')), '30000'))


def build():
    for prog in ('ternq', 'qcrash'):
        subprocess.run([os.path.join(ROOT, 'bin', 'tern'), 'build',
                        os.path.join(ROOT, 'examples', 'queue', prog + '.tn'), '-o', os.path.join(BIN, prog)],
                       check=True)


def free_port():
    s = socket.socket()
    s.bind(('127.0.0.1', 0))
    port = s.getsockname()[1]
    s.close()
    return port


def up(port, timeout=10):
    t = time.time() + timeout
    while time.time() < t:
        try:
            socket.create_connection(('127.0.0.1', port), 0.2).close()
            return True
        except OSError:
            time.sleep(0.02)
    return False


class Broker:
    def __init__(self, port, data, *flags):
        self.port, self.data, self.flags = port, data, flags
        self.start()

    def start(self):
        self.p = subprocess.Popen([os.path.join(BIN, 'ternq'), '--port', str(self.port), '--data', self.data]
                                  + list(self.flags), stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                                  start_new_session=True)

    def kill(self, sig=signal.SIGKILL):
        try:
            os.kill(self.p.pid, sig)
        except ProcessLookupError:
            pass

    def wait(self, timeout=None):
        try:
            out, _ = self.p.communicate(timeout=timeout)
            return out
        except subprocess.TimeoutExpired:
            return None


def client(*args, timeout=300):
    return subprocess.Popen([os.path.join(BIN, 'qcrash')] + [str(a) for a in args],
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)


def ids(out, tag):
    return [int(m) for m in re.findall(rf'^{tag} (\d+)$', out, re.M)]


def verdict(name, acked, got):          # got: what a consumer acked (it's done with)
    lost = sorted(set(acked) - set(got))
    extra = set(got) - set(range(N))
    dups = len(got) - len(set(got))
    ok = not lost and not extra
    print(f"{name}: {len(acked)} acked, {len(set(got))} delivered ({dups} duplicates), "
          f"{len(lost)} acked but lost{': ' + str(lost[:10]) if lost else ''} -> {'OK' if ok else 'FAILED'}")
    return ok


def kill9():
    port, data = free_port(), tempfile.mkdtemp(prefix='qcrash-')
    b = Broker(port, data, '--visibility-ms', '1000')
    up(port)
    addr = f"127.0.0.1:{port}"
    client('consume', addr, '-', 'q', 'later', 100).communicate()     # a group that reads only at the end
    prod = client('produce', addr, '-', 'q', N)
    live = client('consume', addr, '-', 'q', 'live', 4000, 7)      # leaves every 7th unacked at first
    kills = 0
    while prod.poll() is None and kills < 30:      # (then it runs to the end undisturbed)
        time.sleep(random.uniform(0.2, 0.8))
        b.kill()
        b.wait()
        kills += 1
        b.start()
        up(port)
    print(f"  producer done after {kills} kills", flush=True)
    acked = ids(prod.communicate()[0], 'acked')
    live_got = ids(live.communicate()[0], 'done')
    print("  live consumer done", flush=True)
    drain_live = ids(client('consume', addr, '-', 'q', 'live', 1500).communicate()[0], 'done')
    later = ids(client('consume', addr, '-', 'q', 'later', 1500).communicate()[0], 'done')
    b.kill()
    b.wait()
    shutil.rmtree(data, ignore_errors=True)
    print(f"kill9: the broker was killed {kills} times")
    a = verdict("  group that consumed during the crashes", acked, live_got + drain_live)
    return verdict("  group that read everything at the end", acked, later) and a


def failover(replicas):
    pp, fp = free_port(), free_port()
    pdata, fdata = tempfile.mkdtemp(prefix='qcrash-p-'), tempfile.mkdtemp(prefix='qcrash-f-')
    p = Broker(pp, pdata, '--replicas', str(replicas))
    up(pp)
    f = Broker(fp, fdata, '--follow', f"127.0.0.1:{pp}", '--promote-ms', '500')
    time.sleep(0.3)
    addrs = f"127.0.0.1:{pp},127.0.0.1:{fp}"
    client('consume', addrs, '-', 'q', 'g', 100).communicate()        # the group exists from the start
    prod = client('produce', addrs, '-', 'q', N, N // 2)              # (a two-second run)
    time.sleep(random.uniform(0.5, 1.5))
    p.kill()
    p.wait()
    acked = ids(prod.communicate()[0], 'acked')
    got = ids(client('consume', addrs, '-', 'q', 'g', 2000).communicate()[0], 'done')
    f.kill()
    f.wait()
    shutil.rmtree(pdata, ignore_errors=True)
    shutil.rmtree(fdata, ignore_errors=True)
    return verdict(f"failover, --replicas {replicas}", acked, got)


def fence():
    pp, fp = free_port(), free_port()
    pdata, fdata = tempfile.mkdtemp(prefix='qcrash-p-'), tempfile.mkdtemp(prefix='qcrash-f-')
    p = Broker(pp, pdata, '--replicas', '1')
    up(pp)
    f = Broker(fp, fdata, '--follow', f"127.0.0.1:{pp}", '--promote-ms', '500')
    time.sleep(0.3)
    addrs = f"127.0.0.1:{pp},127.0.0.1:{fp}"
    client('consume', addrs, '-', 'q', 'g', 100).communicate()        # the group exists from the start
    prod = client('produce', addrs, '-', 'q', N, N // 2)              # (a two-second run)
    time.sleep(random.uniform(0.5, 1.5))
    p.kill(signal.SIGSTOP)             # frozen, not dead: its connections stay open but go quiet
    f_up = up(fp, 15)                  # the follower notices the silence and promotes itself
    time.sleep(0.5)
    p.kill(signal.SIGCONT)             # the old primary thaws, hears of the new epoch, and stops
    stopped = p.wait(timeout=15) is not None
    acked = ids(prod.communicate(timeout=120)[0], 'acked')
    got = ids(client('consume', addrs, '-', 'q', 'g', 2000).communicate()[0], 'done')
    f.kill()
    f.wait()
    p.kill()
    shutil.rmtree(pdata, ignore_errors=True)
    shutil.rmtree(fdata, ignore_errors=True)
    print(f"fence: follower promoted {f_up}, old primary stopped by itself {stopped}")
    return verdict("fence", acked, got) and stopped


if __name__ == '__main__':
    which = [a for a in sys.argv[1:] if '=' not in a and a != '--no-build'] or ['kill9', 'failover', 'fence']
    if '--no-build' not in sys.argv:
        build()
    ok = True
    if 'kill9' in which:
        ok = kill9() and ok
    if 'failover' in which:
        ok = failover(1) and ok
        failover(0)                    # informational: asynchronous replication may lose acks
    if 'fence' in which:
        ok = fence() and ok
    sys.exit(0 if ok else 1)
