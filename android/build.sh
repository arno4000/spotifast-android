#!/usr/bin/env bash
# Builds the whole Android package: Soloist runtime, the Rust library, the APK.
# Usage (from anywhere): nix develop ./android --command android/build.sh [gradle task]
# Output: android/app/build/outputs/apk/debug/spotifast-android-debug.apk
set -euo pipefail
cd "$(dirname "$0")/.."

android/soloist/build.sh

# librespot, at the revision Cargo.toml pins, with android/patches applied: built for
# Android only, through cargo's --config patches, so Cargo.toml and the desktop build
# stay as upstream has them. Cargo.lock is put back afterwards for the same reason.
target=${CARGO_TARGET_DIR:-target/android}
rev=$(sed -nE 's/^librespot-core = .*rev = "([0-9a-f]+)".*/\1/p' Cargo.toml)
librespot=$target/librespot-$rev-$(cat android/patches/librespot-*.patch | sha1sum | cut -c1-8)
if [ ! -e "$librespot/.patched" ]; then
  rm -rf "$librespot"
  git clone -q https://github.com/crmne/librespot "$librespot"
  git -C "$librespot" checkout -q "$rev"
  for p in android/patches/librespot-*.patch; do patch -s -d "$librespot" -p1 < "$p"; done
  touch "$librespot/.patched"
fi
patches=()
for crate in audio connect core metadata oauth playback protocol; do
  patches+=(--config "patch.crates-io.librespot-$crate.path=\"$(realpath "$librespot/$crate")\"")
done
cp Cargo.lock "$target/Cargo.lock.upstream"
trap 'cp "$target/Cargo.lock.upstream" Cargo.lock' EXIT

# cargo-ndk puts the library (and libc++_shared.so if needed) in jniLibs/arm64-v8a/
# cdylib only here, so upstream's [lib] stays as it is; no default features
# leaves out MilkDrop and the macOS/Windows Soloist audio adapters.
CARGO_TARGET_DIR=$target \
  cargo ndk -t arm64-v8a --platform 31 -o android/app/src/main/jniLibs \
  rustc --lib --crate-type cdylib --release --no-default-features "${patches[@]}"
gradle -p android/app "${1:-assembleDebug}"
