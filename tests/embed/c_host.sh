#!/bin/sh
# examples/embed: a C program linking a Tern static library, calling it from two threads.
# The call that fails with a runtime error leaks nothing: the error unwinds through the
# owned values' cleanups on its way back to the host.
set -e
../../examples/embed/run.sh 2>stats.tmp
grep -o '[0-9]* leaked' stats.tmp
rm -f stats.tmp
