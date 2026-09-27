#!/bin/sh
# examples/embed: a C program linking a Tern static library, calling it from two threads.
# The one expected leak is from the call that fails with a runtime error (its half-built
# values are abandoned when the error unwinds).
set -e
../../examples/embed/run.sh 2>stats.tmp
grep -o '[0-9]* leaked' stats.tmp
rm -f stats.tmp
