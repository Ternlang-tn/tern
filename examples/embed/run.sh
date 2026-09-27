#!/bin/sh
# Build the Tern library, link it into a C program, and run it.
set -e
cd "$(dirname "$0")"
mkdir -p build
python3 ../../ternc.py build --lib lib.tn -o build/libstats.a
cc -O2 host.c -Ibuild build/libstats.a -lm -lpthread -o build/host
./build/host
