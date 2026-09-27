#!/bin/sh
# A Tern library + JNI glue as libstats.so on an Android emulator/device (examples/mobile/android).
set -e
../../examples/mobile/android/run.sh 2>/dev/null | grep -v "pushed"
