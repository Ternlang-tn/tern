#!/bin/sh
# Build libstats.so (Tern + JNI glue) for Android arm64 and run a native test host on a
# connected device or emulator. For an app, copy build/libstats.so to
# app/src/main/jniLibs/arm64-v8a/ and declare the `external fun`s shown in tern_jni.c.
set -e
cd "$(dirname "$0")"
mkdir -p build
NDK=${ANDROID_NDK_HOME:-$(ls -d "$HOME"/Library/Android/sdk/ndk/* | tail -1)}
CC="$NDK/toolchains/llvm/prebuilt/darwin-x86_64/bin/clang --target=aarch64-linux-android24"
# the Tern static library (+ build/stats.h), then one .so with the JNI glue
"${TERN:-../../../bin/tern}" build --lib --target android ../../embed/lib.tn -o build/libstats.a
$CC -O2 -shared -fPIC -Ibuild tern_jni.c -Wl,--whole-archive build/libstats.a -Wl,--no-whole-archive -lm -o build/libstats.so
$CC -O2 host.c -o build/host
ADB=${ADB:-$(command -v adb || echo "$HOME/Library/Android/sdk/platform-tools/adb")}
"$ADB" push build/libstats.so build/host /data/local/tmp/ >/dev/null
"$ADB" shell "cd /data/local/tmp && chmod 755 host && ./host; rm -f host libstats.so"
