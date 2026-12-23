#!/usr/bin/env bash
# build.sh OUT: tests/run's programs for Windows, as OUT/NAME.exe with what each should print
# (NAME.out, NAME.err), for run.sh on a Windows machine. Needs bin/tern and llvm-mingw. A test
# whose package isn't here (deps/ holds them; a clean checkout has none) is named and left out.
set -u; export ONLY="${ONLY:-}"             # (ONLY="NAME...": those alone, with debug information)
[ -n "$ONLY" ] && export CCC_OVERRIDE_OPTIONS="#+-g"                # (clang: one more flag; still optimized)
mkdir -p "$1" && out=$(cd "$1" && pwd)
cd "$(dirname "$0")/.."
one() {
  p=$1; e=${p%.tn}; n=$(basename "$e"); [ "$n" = main ] && n=$(basename "$(dirname "$p")")
  head -1 "$p" | grep -q "unix only" && exit 0
  if [ -n "$ONLY" ]; then case " $ONLY " in *" $n "*) ;; *) exit 0;; esac; fi
  case $n in
    std_redis*) exit 0;;                  # (there is no Redis for Windows)
    queue_*) exit 0;;                     # (examples/queue's broker has a C file for Unix)
  esac
  if ! TERN_STATS=1 ../bin/tern build ${ONLY:+--no-cache} "$p" --target windows -o "$2/$n.exe" 2> "$2/$n.log"; then
    if grep -q "can't find module" "$2/$n.log"; then echo "skip $n (no $(grep -o 'module `[a-z]*' "$2/$n.log" | head -1 | cut -c9-))"; exit 0; fi
    grep -q "not available on" "$2/$n.log" || { echo "FAIL build $n"; head -5 "$2/$n.log"; touch "$2/failed"; }
    exit 0
  fi
  rm -f "$2/$n.log"
  for x in out err; do [ -f "$e.$x" ] && cp "$e.$x" "$2/$n.$x"; done
  # path.join takes "\\" for a separator there, so this pattern isn't an escaped "["
  [ "$n" = std_path ] && sed 's/^\(glob(..x...tn) = \).*/\1[]/' "$e.out" > "$2/$n.out"; exit 0
}
export -f one
ls run/*.tn run/*/main.tn | xargs -P "$(getconf _NPROCESSORS_ONLN)" -I{} bash -c 'one {} '"$out"
echo "$(ls "$out"/*.exe | wc -l) programs"
[ ! -f "$out/failed" ]
