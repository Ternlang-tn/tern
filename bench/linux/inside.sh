#!/bin/bash
# Runs inside the tern-bench-linux container (see run.tn): copy the repo, fetch dependencies,
# run the requested benchmarks, and leave their output in /out.
set -e
mkdir -p /out
bash /src/bench/linux/copy.sh
cd /work
for d in bench/rust bench/async/rust bench/web2/rust; do (cd $d && cargo fetch -q); done
for d in bench/go bench/async/go bench/web2/go bench/web2/load; do (cd $d && go mod download); done
export RUNS=${RUNS:-7}
for what in "$@"; do
    echo "== $what: $(uptime)" >&2
    case $what in
        compute) bin/tern run bench/run.tn > /out/compute.md 2>&1 ;;
        async) bin/tern run bench/async/run.tn > /out/async.md 2>&1 ;;
        web2) THREADS=1 bin/tern run bench/web2/run.tn > /out/web2.md 2>&1 ;;
        latency) bin/tern run bench/web2/latency.tn > /out/latency.md 2>&1 ;;
        latency4) THREADS=4 LOADS=0.5,0.8,0.95 SERVERS=Tern,Rust bin/tern run bench/web2/latency.tn > /out/latency4.md 2>&1 ;;
        shell) bash ;;
    esac
done
