#!/usr/bin/env bash
# tests/repeat.sh NAME [RUNS] [AT_ONCE]: tests/run/NAME.tn over and over, showing each run whose output or
# leak count is wrong. For a test that fails now and then (not one with a port or file of its own).
cd "$(dirname "$0")" || exit 1
export n=$1 d; d=$(mktemp -d)
TERN_STATS=1 "${TERN:-../bin/tern}" build "run/$n.tn" -o "$d/x" || exit 1
one() {
    "$d/x" > "$d/o$1" 2> "$d/e$1"
    if cmp -s "$d/o$1" "run/$n.out" && grep -q " 0 leaked" "$d/e$1"; then echo ok
    else echo "WRONG #$1: $(diff "run/$n.out" "$d/o$1" | grep '^[<>]' | tr '\n' '|') $(tail -1 "$d/e$1")"; fi
}
export -f one
seq "${2:-200}" | xargs -P "${3:-4}" -I{} bash -c 'one {}' > "$d/all"
grep -v '^ok' "$d/all" | head -20
echo "$n: $(grep -c '^ok' "$d/all") of ${2:-200} right, ${3:-4} at a time"
! grep -q '^WRONG' "$d/all"; r=$?; rm -rf "$d"; exit $r
