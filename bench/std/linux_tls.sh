#!/bin/bash
# The Linux TLS server benchmark (bench/std/results.md). Run inside one container with the
# server binaries and tlsload in /w and cert.pem / key.pem / ca.pem in /w and /w/std:
#   docker run --rm --cpuset-cpus=0-3 -v DIR:/w IMAGE bash /w/linux_tls.sh ROUNDS SECS
# (IMAGE: debian:bookworm + libssl3 libsqlite3-0). One server thread on CPU 0, load on CPUs
# 1-3. RATE_KA / RATE_HS add an open-loop pass at those rates (ONLY_OPEN=1: just that);
# SERVERS reorders or picks servers.
ROUNDS=${1:-3}; SECS=${2:-10}; C=50
cd /w/std
servers="${SERVERS:-tern_awslc tern_ossl rust go}"
cmd() { case $1 in
  tern_awslc) echo "env TERN_ASYNC_THREADS=1 TERN_THREADS=1 /w/tern_awslc";;
  tern_ossl)  echo "env TERN_ASYNC_THREADS=1 TERN_THREADS=1 /w/tern_ossl";;
  rust)       echo "/w/rust_tlsserver";;
  go)         echo "env GOMAXPROCS=1 /w/go_server";;
esac; }
ticks() { awk '{print $14+$15}' /proc/$1/stat; }
load() { GOMAXPROCS=3 taskset -c 1-3 /w/tlsload https://localhost:18443/ "$@"; }
start() {
  taskset -c 0 $(cmd $1) 18443 >/dev/null 2>&1 & PID=$!
  for i in $(seq 100); do bash -c 'exec 3<>/dev/tcp/127.0.0.1/18443' 2>/dev/null && break; sleep 0.05; done
  load keepalive $C 2 >/dev/null
}
measure() {  # name mode [rate]
  t0=$(ticks $PID); out=$(load $2 $C $SECS $3); t1=$(ticks $PID)
  rps=$(echo "$out" | awk '/_rps/{print $2}'); p99=$(echo "$out" | awk '/_p99/{print $2}'); err=$(echo "$out" | awk '/errors/{print $2}')
  n=$((rps*SECS)); us=$(awk -v d=$((t1-t0)) -v n=$n 'BEGIN{printf "%.1f", n? d*10000/n : 0}')
  echo "$1 $2${3:+@$3} rps=$rps cpu_us=$us p99_ms=$p99 errors=$err"
}
for s in $servers; do b=$(cmd $s | awk '{print $NF}'); echo "size $s $(stat -c %s $b) ldd: $(ldd $b 2>&1 | awk '{print $1}' | tr '\n' ' ')"; done
[ -n "$ONLY_OPEN" ] || for r in $(seq $ROUNDS); do for s in $servers; do
  start $s; measure $s keepalive; measure $s handshake; kill $PID; wait $PID 2>/dev/null
done; done
# open loop at equal load: RATE_KA / RATE_HS (set from the closed-loop numbers)
[ -z "$RATE_KA" ] && exit 0
for r in $(seq $ROUNDS); do for s in $servers; do
  start $s; measure $s keepalive $RATE_KA; measure $s handshake $RATE_HS; kill $PID; wait $PID 2>/dev/null
done; done
