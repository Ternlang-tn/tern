#!/bin/sh
# Uploads build/release/ (from tools/release/package.sh) and install.sh to the private download
# area: s3://tern-dist-938145531430 behind CloudFront, under a secret path segment, so only
# people given the URL can install. Nothing is listed or linked anywhere; the bucket is private
# (CloudFront reads it through an origin access control) and has no list permission.
#
#     tools/release/package.sh && tools/release/publish.sh
#     tools/release/publish.sh --url      print the install command, upload nothing
#
# The secret is ~/tern/config/tern-install-token (gitignored). To cut off old links, replace
# that file with a new random string and publish again (then delete the old prefix in S3).
set -eu
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="${OUT:-$ROOT/build/release}"
BUCKET=tern-dist-938145531430
DOMAIN=dxip8h5rbohq9.cloudfront.net        # distribution E305WNW97BGVSP (stackgrep account)
TOKEN_FILE="$HOME/tern/config/tern-install-token"
export AWS_PROFILE="${AWS_PROFILE:-stackgrep}" AWS_REGION=us-east-1

TOKEN="$(cat "$TOKEN_FILE")"
[ -n "$TOKEN" ] || { echo "publish: $TOKEN_FILE is empty" >&2; exit 1; }
BASE="https://$DOMAIN/$TOKEN"
if [ "${1:-}" = "--url" ]; then
    echo "curl -fsSL $BASE/install.sh | sh"
    exit 0
fi
[ -f "$OUT/SHA256SUMS" ] || { echo "publish: no $OUT/SHA256SUMS: run tools/release/package.sh first" >&2; exit 1; }
(cd "$OUT" && shasum -a 256 -c SHA256SUMS >/dev/null) || { echo "publish: $OUT doesn't match its SHA256SUMS" >&2; exit 1; }

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
sed "s|__TERN_BASE__|$BASE|" "$ROOT/tools/release/install.sh" > "$tmp/install.sh"
# tarballs first, then the sums, then the script: a download mid-publish sees a matching set
for f in "$OUT"/tern-*.tar.gz; do
    aws s3 cp --only-show-errors "$f" "s3://$BUCKET/$TOKEN/$(basename "$f")" --content-type application/gzip
done
aws s3 cp --only-show-errors "$OUT/SHA256SUMS" "s3://$BUCKET/$TOKEN/SHA256SUMS" --content-type text/plain
aws s3 cp --only-show-errors "$tmp/install.sh" "s3://$BUCKET/$TOKEN/install.sh" --content-type text/x-shellscript
echo "publish: uploaded $(ls "$OUT"/tern-*.tar.gz | wc -l | tr -d ' ') tarballs ($(cat "$OUT"/SHA256SUMS | wc -l | tr -d ' ') sums)"
echo "install with:  curl -fsSL $BASE/install.sh | sh"
