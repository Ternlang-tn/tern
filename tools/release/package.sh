#!/bin/sh
# Packages Tern for the hosted installer (tools/release/install.sh): one tarball per platform,
# each a ready Tern root (bin/tern + runtime/, library/, tools/, templates/, docs/, index/),
# plus SHA256SUMS. The compiler is cross-built by bin/tern: Linux builds are static (musl, via
# Docker), so one binary runs on any distribution.
#
#     tools/release/package.sh              all four platforms into build/release/
#     tools/release/package.sh macos-arm64  just the ones named
#     tools/release/package.sh windows-x86_64   (only by name; needs llvm-mingw, see docs/guides/windows.md)
#     OUT=dir tools/release/package.sh
#
# Tarballs are named tern-<platform>.tar.gz (no version, so the installer's URL stays fixed);
# the version (ROOT/VERSION, plus the commit) is in VERSION inside each and in `tern version`.
set -eu
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="${OUT:-$ROOT/build/release}"
TERN="$ROOT/bin/tern"
VERSION="$(cat "$ROOT/VERSION")"        # the one place the version is written
REV="$(git -C "$ROOT" rev-parse --short HEAD)"
platforms="${*:-macos-arm64 macos-x86_64 linux-arm64 linux-x86_64}"

target_of() {
    case "$1" in
        macos-arm64) echo native ;;
        macos-x86_64) echo macos-x86_64 ;;
        linux-arm64) echo linux-static ;;
        linux-x86_64) echo linux-static-x86_64 ;;
        windows-x86_64) echo windows ;;
        *) echo "release: unknown platform $1 (macos-arm64 macos-x86_64 linux-arm64 linux-x86_64 windows-x86_64)" >&2; exit 64 ;;
    esac
}

[ "$platforms" = windows-x86_64 ] || [ "$(uname -s)-$(uname -m)" = "Darwin-arm64" ] || { echo "release: run on an arm64 Mac (macos-arm64 is the native build); windows-x86_64 alone can be made anywhere" >&2; exit 1; }
mkdir -p "$OUT"
(cd "$ROOT" && "$TERN" get >/dev/null)          # deps/ as tern.lock has it (shipped below)
BUNDLE="$OUT/bundle"
rm -rf "$BUNDLE"
mkdir -p "$BUNDLE"
bundle_names="$(sed -n 's/^\([a-z_][a-z0-9_]*\) = .*$/\1/p' "$ROOT/tern.mod")"
for name in $bundle_names; do
    url="$(sed -n "s/^$name = \(.*\)@[^@]*\$/\1/p" "$ROOT/tern.mod")"
    git clone --quiet --bare --no-tags "$url" "$BUNDLE/$name.git"   # (main + every tag below)
    git -C "$BUNDLE/$name.git" fetch --quiet origin '+refs/tags/*:refs/tags/*'
    git -C "$BUNDLE/$name.git" remote remove origin
    rm -rf "$BUNDLE/$name.git/hooks"
    git -C "$BUNDLE/$name.git" gc --quiet --prune=now
done
for p in $platforms; do
    t="$(target_of "$p")"
    exe=tern; [ "$t" = windows ] && exe=tern.exe
    stage="$OUT/stage-$p/tern"
    rm -rf "$OUT/stage-$p"
    mkdir -p "$stage/bin" "$stage/compiler/targets"
    echo "release: $p (tern build --target $t)"
    TERN_ROOT="$ROOT" "$TERN" build "$ROOT/compiler/main.tn" --target "$t" -o "$stage/bin/$exe"
    # the source tree the compiler reads at build time (git-tracked files only: no scratch)
    git -C "$ROOT" ls-files -z runtime library tools templates docs index llms.txt llms-full.txt \
            README.md LICENSE-APACHE LICENSE-MIT compiler/targets/awslc.txt compiler/targets/docker |
        tr '\0' '\n' | grep -v -e '^tools/site/' -e '^docs/_home/' -e '^docs/_site/' -e '\.orig$' |
        while IFS= read -r f; do
            mkdir -p "$stage/$(dirname "$f")"
            cp "$ROOT/$f" "$stage/$f"
        done
    # the first-party packages (tern.mod: roost, auth, ...) as bare repositories with all their
    # tags, which `tern get` uses before the network (tools/pkg.tn: bundled), so they
    # install offline
    mkdir -p "$stage/bundled"
    for name in $bundle_names; do
        cp -R "$BUNDLE/$name.git" "$stage/bundled/$name.git"
        printf '%s\n' "$(sed -n "s/^$name = \(.*\)@[^@]*\$/\1/p" "$ROOT/tern.mod")" > "$stage/bundled/$name.url"
    done
    # ... and checked out, with the root tern.mod and tern.lock: what `tern migrate` and
    # `tern sqlgen` (tools/migrate.tn, tools/sqlgen.tn) import, and `tern guide NAME` reads
    cp "$ROOT/tern.mod" "$ROOT/tern.lock" "$stage/"
    mkdir -p "$stage/deps"
    for name in $bundle_names; do
        cp -R "$ROOT/deps/$name" "$stage/deps/$name"
    done
    printf '%s\n' "$VERSION ($REV)" > "$stage/VERSION"
    # (no AppleDouble ._ files or xattrs: GNU tar warns, and tern would compile ._x.tn)
    [ "$(uname -s)" = Darwin ] && mac=--no-mac-metadata || mac=
    COPYFILE_DISABLE=1 tar --no-xattrs $mac -C "$OUT/stage-$p" -czf "$OUT/tern-$p.tar.gz" tern
    rm -rf "$OUT/stage-$p"
done
rm -rf "$BUNDLE"
(cd "$OUT" && shasum -a 256 tern-*.tar.gz > SHA256SUMS)
cat "$OUT/SHA256SUMS"
ls -la "$OUT"
