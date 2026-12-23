#!/bin/sh
# Uploads build/release/ (from tools/release/package.sh) to the public download area:
# s3://tern-dist-938145531430 behind CloudFront, as releases/VERSION/ and releases/latest/.
# install.sh (https://ternlang.dev/install.sh, deployed with the site) downloads latest/.
#
#     tools/release/package.sh && tools/release/package.sh windows-x86_64 && tools/release/publish.sh
#
# A release: put the new number in VERSION (the only place it's written), commit, tag it
# (git tag -a vX.Y.Z), push main and the tag, then package and publish.
set -eu
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="${OUT:-$ROOT/build/release}"
BUCKET=tern-dist-938145531430              # private; CloudFront reads it through an origin access control
export AWS_PROFILE="${AWS_PROFILE:-stackgrep}" AWS_REGION=us-east-1   # distribution E305WNW97BGVSP

[ -f "$OUT/SHA256SUMS" ] || { echo "publish: no $OUT/SHA256SUMS: run tools/release/package.sh first" >&2; exit 1; }
(cd "$OUT" && shasum -a 256 -c SHA256SUMS >/dev/null) || { echo "publish: $OUT doesn't match its SHA256SUMS" >&2; exit 1; }
VERSION="$(tar -xzOf "$(ls "$OUT"/tern-*.tar.gz | head -1)" tern/VERSION | cut -d' ' -f1)"
[ -n "$VERSION" ] || { echo "publish: no VERSION in the tarballs" >&2; exit 1; }

# every platform the live release has must be in this one: SHA256SUMS is replaced whole, and an
# installer (install.sh, install.ps1) whose platform isn't in it stops working
aws s3 cp --only-show-errors "s3://$BUCKET/releases/latest/SHA256SUMS" - | while read -r _ name; do
    [ -f "$OUT/$name" ] || { echo "publish: the live release has $name, $OUT doesn't: package it too (tools/release/package.sh PLATFORM; windows-x86_64 is only built by name)" >&2; exit 1; }
done || exit 1

# the versioned copy first, then latest/: tarballs before
# the sums, so a download mid-publish sees a matching set or fails its checksum and is retried
for dir in "releases/v$VERSION" releases/latest; do
    for f in "$OUT"/tern-*.tar.gz; do
        aws s3 cp --only-show-errors "$f" "s3://$BUCKET/$dir/$(basename "$f")" --content-type application/gzip
    done
    aws s3 cp --only-show-errors "$OUT/SHA256SUMS" "s3://$BUCKET/$dir/SHA256SUMS" --content-type text/plain
done
echo "publish: Tern $VERSION, $(ls "$OUT"/tern-*.tar.gz | wc -l | tr -d ' ') tarballs, in releases/v$VERSION/ and releases/latest/"
echo "install with:  curl -fsSL https://ternlang.dev/install.sh | sh   (after tools/site/deploy.sh)"
