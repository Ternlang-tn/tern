#!/bin/sh
set -eu
# DB_PATH is relative to the caller's directory, so don't cd.
dir=$(cd "$(dirname "$0")" && pwd)
[ -f "$dir/dist/server.js" ] || { echo "not built: run ./build.sh first" >&2; exit 1; }
NODE_ENV=production exec node "$dir/dist/server.js"
