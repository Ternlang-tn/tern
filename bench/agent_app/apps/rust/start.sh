#!/bin/sh
# Runs the built server in the foreground. DB_PATH is relative to where you run this.
set -eu
bin="$(dirname "$0")/target/release/shortener"
[ -x "$bin" ] || { echo "not built yet: run ./build.sh first" >&2; exit 1; }
exec "$bin"
