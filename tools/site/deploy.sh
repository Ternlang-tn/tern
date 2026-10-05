#!/bin/sh
# Publishes ternlang.dev: builds the pre-launch site (tools/site/main.tn --no-docs: the home,
# ternTS and 404 pages, no docs) and pushes it to the main branch of the GitHub Pages repo,
# Ternlang-tn/ternlang.dev, which holds only the built files. Pages serves that branch's root.
#
#     tools/site/deploy.sh             build, show what changed, push
#     tools/site/deploy.sh --dry-run   build and show what would change, push nothing
#     REPO=owner/name tools/site/deploy.sh
#
# Needs git access to the repo (ssh) and the ternts checkout beside this one for ternts.wasm.
set -eu
REPO="${REPO:-Ternlang-tn/ternlang.dev}"
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="$ROOT/build/site"
WORK="$ROOT/build/site-deploy"

tern run "$ROOT/tools/site/main.tn" -- --no-docs -o "$OUT"
[ -f "$OUT/ts/ternts.wasm" ] || { echo "deploy: $OUT/ts/ternts.wasm missing: the ternTS playground wouldn't run" >&2; exit 1; }

if [ -d "$WORK/.git" ]; then
    git -C "$WORK" fetch -q origin
    git -C "$WORK" reset -q --hard origin/main 2>/dev/null || true
else
    rm -rf "$WORK"
    git clone -q "git@github.com:$REPO.git" "$WORK"
fi
# replace everything but .git with the fresh build
find "$WORK" -mindepth 1 -maxdepth 1 ! -name .git -exec rm -rf {} +
cp -R "$OUT"/. "$WORK"/
git -C "$WORK" add -A
if git -C "$WORK" diff --cached --quiet; then
    echo "deploy: nothing changed"
    exit 0
fi
git -C "$WORK" diff --cached --stat
if [ "${1:-}" = "--dry-run" ]; then
    echo "deploy: dry run, nothing pushed"
    exit 0
fi
SRC="$(git -C "$ROOT" rev-parse --short HEAD)"
git -C "$WORK" commit -q -m "Build from tern $SRC"
git -C "$WORK" push -q origin HEAD:main
echo "deploy: pushed to $REPO (tern $SRC); https://ternlang.dev in a minute or two"
