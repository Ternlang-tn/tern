#!/usr/bin/env python3
"""The benchmarks on Linux (epoll), in a Docker container: compute (bench/run.py), tasks and
channels (bench/async), the web servers at 1 thread (bench/web2/run.py) and latency under load
(bench/web2/latency.py), for Tern, Rust and Go, with the toolchains in ./Dockerfile.

    python3 bench/linux/run.py [compute] [async] [web2] [latency]      (default: all four)

The repo is mounted read-only and copied inside the container (so the macOS binaries and
target/ directories are untouched); crates and Go modules are cached in two Docker volumes.
Output goes to bench/linux/out/*.md. On macOS, Docker runs Linux in a VM (Docker Desktop):
the numbers exercise the epoll code paths but carry the VM's overhead.

CPUS (default 4) pins the container to that many of the VM's CPUs (--cpuset-cpus, not a CFS
quota, which would add throttling stalls to the latency numbers) so the machine stays usable;
the web load generator gets CPUS - 1 of them."""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
WHAT = sys.argv[1:] or ['compute', 'async', 'web2', 'latency']

os.makedirs(os.path.join(HERE, 'out'), exist_ok=True)
subprocess.run(['docker', 'build', '-q', '-t', 'tern-bench-linux', HERE], check=True, stdout=subprocess.DEVNULL)
tty = ['-it'] if WHAT == ['shell'] else []
cpus = int(os.environ.get('CPUS', '4'))
subprocess.run(['docker', 'run', '--rm', *tty, '--name', 'tern-bench-linux-run',
                f'--cpuset-cpus=0-{cpus - 1}', '-e', f"RUNS={os.environ.get('RUNS', '7')}",
                '-e', f'LOADPROCS={max(1, cpus - 1)}',
                '-v', f'{ROOT}:/src:ro', '-v', f"{os.path.join(HERE, 'out')}:/out",
                '-v', 'tern-bench-cargo:/usr/local/cargo/registry', '-v', 'tern-bench-gomod:/root/go/pkg/mod',
                'tern-bench-linux', 'bash', '/src/bench/linux/inside.sh', *WHAT], check=True)
