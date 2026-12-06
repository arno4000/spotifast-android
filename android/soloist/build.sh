#!/usr/bin/env bash
# Builds the glibc-side runtime that lets Spotify's Linux/arm64 "soloist" binary run inside
# an Android app, and drops it into the Gradle project's jniLibs as lib*.so files.
#
# Run inside the dev shell (`nix develop ./android`), which provides:
#   SOLOIST_CROSS_CC  aarch64 glibc cross gcc
#   SOLOIST_GLIBC     directory with ld-linux-aarch64.so.1, libc.so.6, libm, libpthread, libdl, librt
#   SOLOIST_GCC_LIB   directory with libgcc_s.so.1, libatomic.so.1
#   ANDROID_NDK_HOME  only for the optional soltrace diagnostic (SOLTRACE=1)
# Optional: SOLOIST=/path/to/soloist bundles a local binary as libsoloist.so (testing only; the
# app downloads the real one at runtime).
set -euo pipefail
cd "$(dirname "$0")"
: "${SOLOIST_CROSS_CC:?run inside 'nix develop ./android'}" "${SOLOIST_GLIBC:?}" "${SOLOIST_GCC_LIB:?}"

CC=$SOLOIST_CROSS_CC
OUT=out
JNI=../app/src/main/jniLibs/arm64-v8a
CFLAGS="-O2 -fPIC -Wall -Wextra -fvisibility=hidden -Ishim/include"

rm -rf "$OUT"; mkdir -p "$OUT"
# libpulse.so.0 replacement: soloist's audio backend, forwarding PCM to the app
$CC $CFLAGS -shared -Wl,-soname,libpulse.so.0 -o "$OUT/libpulse.so.0" shim/pulse_shim.c -lpthread
# preloaded interposer: DNS, path mapping, seccomp SIGSYS -> ENOSYS, crashpad spawn refusal
$CC $CFLAGS -shared -Wl,-soname,libsolcompat.so -o "$OUT/libsolcompat.so" shim/compat_shim.c -ldl

for f in ld-linux-aarch64.so.1 libc.so.6 libm.so.6 libpthread.so.0 libdl.so.2 librt.so.1; do
  cp -L "$SOLOIST_GLIBC/$f" "$OUT/$f"
done
for f in libgcc_s.so.1 libatomic.so.1; do cp -L "$SOLOIST_GCC_LIB/$f" "$OUT/$f"; done
chmod u+w "$OUT"/*
python3 -I tools/patch_glibc.py "$OUT/ld-linux-aarch64.so.1" "$OUT/libc.so.6"
chmod 755 "$OUT"/*

# Android only extracts lib*.so from the APK, and only files in the native lib dir may be
# executed. Ship everything under such names; the app symlinks the real sonames to them.
mkdir -p "$JNI"
rm -f "$JNI"/libglibc_*.so "$JNI"/libsol*.so "$JNI"/libsoloist.so
cp "$OUT/ld-linux-aarch64.so.1" "$JNI/libglibc_ld.so"
cp "$OUT/libc.so.6"             "$JNI/libglibc_c.so"
cp "$OUT/libm.so.6"             "$JNI/libglibc_m.so"
cp "$OUT/libpthread.so.0"       "$JNI/libglibc_pthread.so"
cp "$OUT/libdl.so.2"            "$JNI/libglibc_dl.so"
cp "$OUT/librt.so.1"            "$JNI/libglibc_rt.so"
cp "$OUT/libgcc_s.so.1"         "$JNI/libglibc_gcc_s.so"
cp "$OUT/libatomic.so.1"        "$JNI/libglibc_atomic.so"
cp "$OUT/libpulse.so.0"         "$JNI/libsolpulse.so"
cp "$OUT/libsolcompat.so"       "$JNI/libsolcompat.so"

if [ -n "${SOLOIST:-}" ]; then
  cp "$SOLOIST" "$JNI/libsoloist.so"; chmod 755 "$JNI/libsoloist.so"
fi

# Optional diagnostic launcher (SOLTRACE=1, needs the NDK): reports seccomp-trapped syscalls.
if [ -n "${SOLTRACE:-}" ]; then
  "$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android31-clang" \
    -O2 -Wall -o "$JNI/libsoltrace.so" tools/soltrace.c
fi

ls -la "$JNI"
