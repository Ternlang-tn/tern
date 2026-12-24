#!/bin/sh
set -eu
cd "$(dirname "$0")"

node -e 'if (+process.versions.node.split(".")[0] < 24) { console.error("Node 24 or newer is required"); process.exit(1) }'

# Install only when the lockfile is newer than what is installed.
if [ ! -f node_modules/.package-lock.json ] || [ package-lock.json -nt node_modules/.package-lock.json ]; then
  npm ci --no-audit --no-fund
fi

rm -rf dist
npm run build
