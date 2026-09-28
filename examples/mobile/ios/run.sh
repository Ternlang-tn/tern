#!/bin/sh
# Build the Tern library for the iOS Simulator, link it into a Swift program, and run it there.
# (For a device: --target ios; for an app: add build/libstats.a + build/stats.h to Xcode.)
set -e
cd "$(dirname "$0")"
mkdir -p build
"${TERN:-../../../bin/tern}" build --lib --target ios-sim ../../embed/lib.tn -o build/libstats.a
xcrun --sdk iphonesimulator swiftc -O -target arm64-apple-ios15.0-simulator \
    -import-objc-header build/stats.h main.swift build/libstats.a -o build/host
booted=$(xcrun simctl list devices booted | grep -c Booted || true)
if [ "$booted" = "0" ]; then
    dev=$(xcrun simctl list devices available | grep -m1 iPhone | sed -E 's/.*\(([0-9A-F-]{36})\).*/\1/')
    xcrun simctl boot "$dev" && xcrun simctl bootstatus "$dev" >/dev/null
fi
xcrun simctl spawn booted "$PWD/build/host"
