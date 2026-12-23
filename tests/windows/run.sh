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
  echo "FAIL $n (status $rc)"; diff "$exp" "$r.out" | head -8; tail -c 600 "$r.err"; exit 0
}
export -f one
ls "$dir"/*.exe | xargs -P 4 -I{} bash -c 'one {}' | tee "$dir/log.txt" | grep -v '^ok '
echo "$(grep -c '^ok ' "$dir/log.txt") passed, $(grep -c '^FAIL ' "$dir/log.txt") failed"
! grep -q '^FAIL ' "$dir/log.txt"
