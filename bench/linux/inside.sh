#!/bin/bash
# Runs inside the tern-bench-linux container (see run.py): copy the repo, fetch dependencies,
# run the requested benchmarks, and leave their output in /out.
set -e
mkdir -p /work /out
tar -C /src --no-wildcards-match-slash --exclude=.git --exclude='./*/target' --exclude='./*/*/target' --exclude='./*/*/*/target' --exclude='./bench/bin' --exclude='./bench/*/bin' \
    --exclude='./bench/*/bin_*' --exclude='./build' -cf - . | tar -C /work -xf -
cd /work
for d in bench/rust bench/async/rust bench/web2/rust; do (cd $d && cargo fetch -q); done
for d in bench/go bench/async/go bench/web2/go bench/web2/load; do (cd $d && go mod download); done
export RUNS=${RUNS:-7}
for what in "$@"; do
    echo "== $what: $(uptime)" >&2
    case $what in
        compute) python3 -u bench/run.py > /out/compute.md 2>&1 ;;
        async) python3 -u bench/async/run.py > /out/async.md 2>&1 ;;
        web2) THREADS=1 python3 -u bench/web2/run.py > /out/web2.md 2>&1 ;;
        latency) python3 -u bench/web2/latency.py > /out/latency.md 2>&1 ;;
        shell) bash ;;
    esac
done
