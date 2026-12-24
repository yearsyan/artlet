#!/usr/bin/env bash
set -euo pipefail

src="$(cd "$(dirname "$0")" && pwd)"
dest="${1:?Usage: build.sh <plugins-dir>}"
toolchain="${ANDROID_NDK_HOME:?Set ANDROID_NDK_HOME}/toolchains/llvm/prebuilt"
case "$(uname -s)" in
    Linux) toolchain+=/linux-x86_64 ;;
    Darwin) toolchain+=/darwin-x86_64 ;;
    *) exit 1 ;;
esac
for abi in x86_64 arm64-v8a; do
    arch=$abi
    if [[ "$abi" == arm64-v8a ]]; then arch=aarch64; fi
    dir="$dest/webview-system/lib/$abi"
    mkdir -p "$dir"
    "$toolchain/bin/$arch-linux-android29-clang++" -std=c++17 -O2 -fPIC -shared \
        -nostdlib++ -fno-exceptions -fno-rtti -Wl,-z,max-page-size=16384 \
        -Wl,-soname,libwebviewchromium_plat_support.so "$src/platform.cpp" \
        -o "$dir/libwebviewchromium_plat_support.so"
done
