#!/bin/bash
# Inside the tern-bench-linux container: copy the read-only checkout at /src to /work (without
# .git, build outputs, or macOS binaries) and build bin/tern there from bootstrap/ternc.c.
set -e
mkdir -p /work
tar -C /src --no-wildcards-match-slash --exclude=.git --exclude='./*/target' --exclude='./*/*/target' \
    --exclude='./*/*/*/target' --exclude='./bin' --exclude='./build' --exclude='./bench/bin' \
    --exclude='./bench/*/bin' --exclude='./bench/*/bin_*' --exclude='./bench/*/*/bin_*' -cf - . | tar -C /work -xf -
cd /work && ./install.sh /usr/local/bin >/dev/null
