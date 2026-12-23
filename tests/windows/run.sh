#!/usr/bin/env bash
# run.sh DIR: runs what build.sh made, on Windows (Git Bash), and compares what it prints
set -u
dir=$(cd "$1" && pwd); cd "$(dirname "$0")/.."
export dir
MSYS_NO_PATHCONV=1 cmd /c "if not exist \\tmp mkdir \\tmp"          # the tests write under /tmp: that directory of this drive
one() {
  n=$(basename "$1" .exe); r=$dir/r-$n
  timeout 90 "$1" > "$r.out" 2> "$r.all" < /dev/null; rc=$?
  grep -v '^-- memory:' "$r.all" | grep -v '^$' > "$r.err"
  exp=$dir/$n.out; [ -f "$exp" ] || exp=/dev/null
  if [ -f "$dir/$n.err" ]; then [ $rc = 2 ] && cmp -s "$r.err" "$dir/$n.err" && cmp -s "$r.out" "$exp" && { echo "ok   $n"; exit 0; }
  elif [ $rc = 0 ] && cmp -s "$r.out" "$exp" && ! grep -q ' [1-9][0-9]* leaked' "$r.all"; then echo "ok   $n"; exit 0; fi
  echo "$1" >> "$dir/failed.txt"; echo "FAIL $n (status $rc)"; diff "$exp" "$r.out" | head -8; tail -c 600 "$r.err"; exit 0
}
export -f one
# AT_ONCE=N: each program 300 times, N at a time, and only that (not for ones with a port or file of their own)
if [ "${AT_ONCE:-1}" -gt 1 ]; then
  again() {
    n=$(basename "$1" .exe); o=$dir/c-$n.$2; want=0; [ -f "$dir/$n.err" ] && want=2
    timeout 60 "$1" > "$o" 2> "$o.e" < /dev/null; rc=$?
    if [ $rc = $want ] && cmp -s "$o" "$dir/$n.out"; then echo ok; else echo "WRONG $n #$2: status $rc $(diff "$dir/$n.out" "$o" | grep '^[<>]' | head -6 | tr '\n' '|') $(grep -v '^-- memory' "$o.e" | tail -2 | tr '\n' '|')"; fi
    rm -f "$o" "$o.e"
  }
  export -f again; bad=0
  for x in "$dir"/*.exe; do seq 300 | xargs -P "$AT_ONCE" -I{} bash -c "again $x {}" > "$dir/many.txt"
    echo "$(basename "$x" .exe): $(grep -c '^ok' "$dir/many.txt") of 300 right, $AT_ONCE at a time"; grep '^WRONG' "$dir/many.txt" | cut -c1-500 | head -12
    grep -q '^WRONG' "$dir/many.txt" && bad=1; done
  exit $bad
fi
ls "$dir"/*.exe | xargs -P 4 -I{} bash -c 'one {}' | tee "$dir/log.txt" | grep -v '^ok '
# what failed, again with nothing beside it: how long it takes, and what it's doing if it hangs.
# RUNS=N: every program, up to N times, until one run hangs or fails
RUNS=${RUNS:-1}; [ "$RUNS" -gt 1 ] && ls "$dir"/*.exe > "$dir/failed.txt"
[ -f "$dir/failed.txt" ] && while read -r x; do
  n=$(basename "$x" .exe)
  for k in $(seq "$RUNS"); do
    t0=$SECONDS; timeout 60 "$x" > "$dir/again.o" 2> "$dir/again.e" < /dev/null & w=$!
    for i in $(seq 100); do kill -0 $w 2>/dev/null && sleep 0.2; done
    if kill -0 $w 2>/dev/null && command -v gdb > /dev/null; then
      pid=$(powershell -NoProfile -Command "(Get-Process '$n')[0].Id" | tr -d '\r')
      timeout 60 gdb -q -batch -p "$pid" -x windows/stuck.gdb 2>&1 | grep -v '^\[New Thread' | cut -c1-900 | head -400
    fi
    wait $w; rc=$?; want=0; [ -f "$dir/$n.err" ] && want=2; [ $rc = $want ] || break
    [ ! -f "$dir/$n.out" ] || cmp -s "$dir/again.o" "$dir/$n.out" || { rc=different; diff "$dir/$n.out" "$dir/again.o" | head -12; break; }
  done
  # a crash, now or the first time: under the debugger until it comes again
  if [ $rc = 139 ] || grep -q "^FAIL $n (status 139)" "$dir/log.txt"; then
    for k2 in $(seq 60); do
      timeout 60 gdb -q -batch -ex "set print thread-events off" -ex run -ex "thread apply all bt 14" -ex "info registers" -ex "x/6i \$pc" "$x" > "$dir/crash.txt" 2>&1 < /dev/null
      grep -q "SIGSEGV" "$dir/crash.txt" && { echo "crash $n, under gdb, try $k2:"; grep -A130 SIGSEGV "$dir/crash.txt" | cut -c1-200; break; }
    done
  fi
  cat "$dir/again.o" "$dir/again.e" > "$dir/again.out"
  echo "alone: $n: run $k: status $rc, $((SECONDS - t0)) s, $(wc -l < "$dir/again.out") lines"; tail -5 "$dir/again.out" | cut -c1-300
done < "$dir/failed.txt"
echo "$(grep -c '^ok ' "$dir/log.txt") passed, $(grep -c '^FAIL ' "$dir/log.txt") failed"
! grep -q '^FAIL ' "$dir/log.txt"
