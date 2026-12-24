#!/bin/sh
# Builds the optimized server into bin/server. Needs Go and a C compiler (for SQLite).
set -eu
cd "$(dirname "$0")"
CGO_ENABLED=1 CGO_CFLAGS="${CGO_CFLAGS:--O3}" go build -trimpath -ldflags="-s -w" -o bin/server .
