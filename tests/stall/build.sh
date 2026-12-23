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
perl -pi -e 's/w->nreq\+\+ \/ TERN_AFD_GROUP % 32/0/' $W; v one-handle
perl -pi -e 's/NULL, 0, 1\);/NULL, 0, 0);/ if /iocp = CreateIo/' $W; v concurrency-0
perl -pi -e 's/^.*WSAIoctl\(tern_w_sock\(fd\), SIO_TCP_INITIAL_RTO.*$//' $W; v no-rto
perl -pi -e 's/^    timeBeginPeriod\(1\);//' $A; v no-timer-period
perl -pi -e 's/^        free\(op\);$//' $A; v keep-ops
perl -pi -e 's/s->limit = s->base - commit;/s->limit = p;/; s/^    if \(!VirtualAlloc\(s->limit - 4096.*$//' $W; v whole-stacks
perl -pi -e 's/SetFileCompletionNotificationModes\(h, FILE_SKIP_SET_EVENT_ON_HANDLE\);//' $W; v set-events
perl -pi -e 's/^    if \(st->drained && !__atomic/    if (0 && !__atomic/' runtime/net.h; cp $W /tmp/w; echo >> $W; v no-drained; git checkout -q runtime/net.h 2>/dev/null || true
ls "$out"
