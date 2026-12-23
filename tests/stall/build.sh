#!/usr/bin/env bash
# (temporary) build.sh OUT: duplex.tn with the runtime changed one way at a time
set -eu
out=$1; mkdir -p "$out"; cd "$(dirname "$0")/../.."; W=runtime/win.h A=runtime/async.h
cp $W /tmp/w; cp $A /tmp/a
v() {   # NAME: whatever was edited since the last one
  [ "$1" = asis ] || ! cmp -s $W /tmp/w || ! cmp -s $A /tmp/a || { echo "no change for $1"; exit 1; }
  "${TERN:-bin/tern}" build --no-cache tests/stall/duplex.tn --target windows -o "$out/$1.exe"; cp /tmp/w $W; cp /tmp/a $A
}
v asis
perl tests/stall/trace.pl < /tmp/w > $W; v trace
ls "$out"
