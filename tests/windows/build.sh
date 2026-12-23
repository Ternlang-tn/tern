#!/usr/bin/env bash
# build.sh OUT: tests/run's programs for Windows, as OUT/NAME.exe with what each should print
# (NAME.out, NAME.err), for run.sh on a Windows machine. Needs bin/tern and llvm-mingw.
set -u
cd "$(dirname "$0")/.." && mkdir -p "$1" && out=$(cd "$1" && pwd)
one() {
  p=$1; e=${p%.tn}; n=$(basename "$e"); [ "$n" = main ] && n=$(basename "$(dirname "$p")")
  head -1 "$p" | grep -q "unix only" && exit 0
  if ! TERN_STATS=1 ../bin/tern build "$p" --target windows -o "$2/$n.exe" 2> "$2/$n.log"; then
    grep -q "not available on" "$2/$n.log" || { echo "FAIL build $n"; head -5 "$2/$n.log"; touch "$2/failed"; }
    exit 0
  fi
  rm -f "$2/$n.log"
  for x in out err; do [ -f "$e.$x" ] && cp "$e.$x" "$2/$n.$x"; done; exit 0
}
export -f one
ls run/*.tn run/*/main.tn | xargs -P "$(getconf _NPROCESSORS_ONLN)" -I{} bash -c 'one {} '"$out"
echo "$(ls "$out"/*.exe | wc -l) programs"
[ ! -f "$out/failed" ]
