#!/bin/sh
# Builds the optimized server into build/server (tern build: -O3 with ThinLTO).
set -eu
cd "$(dirname "$0")"
command -v tern >/dev/null || { echo "tern is not installed: curl -fsSL https://ternlang.dev/install.sh | sh" >&2; exit 1; }
[ -d deps/roost ] && [ -d deps/auth ] || tern get
mkdir -p build
tern build main.tn -o build/server
