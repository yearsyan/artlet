#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Build entirely outside both the checkout and the Linux Soong output tree.
set -euo pipefail
umask 022
[[ $(uname -sm) == 'Darwin arm64' ]] || { echo 'Run on Apple Silicon' >&2; exit 2; }
[[ $# == 3 ]] || { echo "Usage: $0 INPUTS.tar.gz WORK_DIR PACK_DIR" >&2; exit 2; }
src=$(cd "$(dirname "$0")" && pwd)
archive=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
pack=$(python3 -c 'import os,sys; print(os.path.abspath(sys.argv[1]))' "$3")
[[ ! -e $pack && ! -L $pack ]] || { echo "PACK_DIR already exists: $pack" >&2; exit 2; }
if [[ -n ${ARTLET_ANGLE_ARCHIVE:-} ]]; then
    angle=$(cd "$(dirname "$ARTLET_ANGLE_ARCHIVE")" && pwd)/$(basename "$ARTLET_ANGLE_ARCHIVE")
fi
mkdir -p "$2"
cd "$2"
export GIT_CEILING_DIRECTORIES="$PWD"
# The input checksum travels with the export. Reuse only the same patched source tree.
checksum=$(shasum -a 256 "$archive" | cut -d' ' -f1)
[[ $checksum == "$(awk 'NR==1 {print $1}' "$archive.sha256")" ]] || { echo 'Input checksum mismatch' >&2; exit 1; }
art_image="$src/../../patches/art/0001-host-boot-image-basenames.patch"
handles="$src/../../patches/art/0002-host-native-bridge-handles.patch"
dex_batch="$src/../../patches/art/0003-host-parallel-dex.patch"
hwui="$src/../../patches/frameworks-base/0005-artlet-host-hwui-gl.patch"
drawable="$src/../../patches/frameworks-base/0011-host-hwui-buffer-drawable.patch"
sharing="$src/../../patches/frameworks-base/0012-host-hwui-egl-sharing.patch"
functor="$src/../../patches/frameworks-base/0014-host-webview-functor.patch"
canvas="$src/../../patches/frameworks-base/0006-host-surface-canvas-rgba.patch"
skia="$src/../../patches/external-skia/0001-artlet-host-ganesh-gl.patch"
looper="$src/../../patches/frameworks-base/0008-host-ndk-looper.patch"
choreo="$src/../../patches/frameworks-native/0001-host-choreographer.patch"
input="$src/../../patches/frameworks-base/0009-host-ndk-input.patch"
key=$(printf '%s\n' "$checksum" "$(cd "$src" && shasum -a 256 patches/*.patch "../../patches/frameworks-base/${input##*/}" "../../patches/frameworks-base/${looper##*/}" "../../patches/frameworks-native/${choreo##*/}" "../../patches/art/${handles##*/}" "../../patches/art/${dex_batch##*/}" "../../patches/art/${art_image##*/}" "../../patches/frameworks-base/${hwui##*/}" "../../patches/frameworks-base/${drawable##*/}" "../../patches/frameworks-base/${sharing##*/}" "../../patches/frameworks-base/${functor##*/}" "../../patches/frameworks-base/${canvas##*/}" "../../patches/external-skia/${skia##*/}")" | shasum -a 256)
if [[ ! -f .prepared ]]; then
    mkdir source
    tar -xzf "$archive" -C source
    for patch in "$src"/patches/art17-darwin.patch "$src"/patches/libcore-native.patch \
                 "$src"/patches/openjdk-darwin.patch "$src"/patches/skia-darwin.patch \
                 "$src"/patches/framework-darwin.patch "$src"/patches/graphics-darwin.patch \
                 "$src"/patches/activity-darwin.patch "$src"/patches/jit-darwin.patch \
                 "$src"/patches/daemon-park.patch "$src"/patches/native-bridge.patch \
                 "$src"/patches/boot-image.patch; do
        git -C source/aosp apply --check "$patch"
        git -C source/aosp apply "$patch"
    done
    git -C source/aosp/art apply "$art_image"
    git -C source/aosp/art apply "$handles"
    git -C source/aosp/art apply "$dex_batch"
    git -C source/aosp/external/skia apply --include=Artlet.bp "$skia"
    git -C source/aosp/frameworks/base apply "$hwui"
    git -C source/aosp/frameworks/base apply "$canvas"
    git -C source/aosp/frameworks/base apply "$looper"
    # Darwin uses host.cpp and CMake in place of HostRuntime.cpp and Soong.
    git -C source/aosp/frameworks/base apply --include=native/android/input.cpp "$input"
    git -C source/aosp/frameworks/native apply "$choreo"
    git -C source/aosp/frameworks/base apply "$src/patches/hwui-darwin.patch"
    git -C source/aosp/frameworks/base apply "$src/patches/iosurface-darwin.patch"
    git -C source/aosp/frameworks/base apply --include=libs/hwui/platform/artlet/HardwareBufferDrawable.cpp "$drawable"
    git -C source/aosp/frameworks/base apply --include=libs/hwui/platform/artlet/HardwareBufferDrawable.cpp "$sharing"
    git -C source/aosp/frameworks/base apply "$functor"
    tz=source/input/com.android.tzdata/etc/tz
    data=source/aosp/system/timezone/output_data
    mkdir -p "$tz/versioned/10/icu"
    cp "$data"/icu_overlay/{metaZones.res,timezoneTypes.res,windowsZones.res,zoneinfo64.res,LICENSE} "$tz/versioned/10/icu/"
    cp "$data/version/tz_version" "$data/android/tzlookup.xml" "$data/android/telephonylookup.xml" "$tz/"
    cp "$tz"/{tzdata,tz_version,tzlookup.xml,telephonylookup.xml} "$tz/versioned/10/"
    printf '%s\n' "$key" > .prepared
fi
[[ $key == "$(cat .prepared)" ]] || { echo 'Inputs or patches changed. Use a new WORK_DIR.' >&2; exit 2; }
cmp source/inputs.json "$src/../../manifests/android-17.0.0_r2-darwin-arm64.json"
# Keep generated sources, unpacked AOSP, and third-party paths out of the checkout.
cp -Rp "$src"/ref "$src"/framework "$src"/graphics "$src"/*.cmake "$src"/CMakeLists.txt "$src"/*.cc \
    "$src"/{asm.sh,finish_asm.py,prepare.py,coreprep.py} source/
(cd source && python3 prepare.py && python3 coreprep.py)
# Use a matched, standalone arm64 ANGLE release. Never load libraries from Homebrew.
angle=${angle:-$PWD/angle-macos-arm64.tar.gz}
if [[ -z ${ARTLET_ANGLE_ARCHIVE:-} && ! -f $angle ]]; then
    curl --fail --location --retry 2 --output "$angle.part" \
        https://github.com/kivy/angle-builder/releases/download/chromium-7151_rev1/angle-macos-arm64.tar.gz
    mv "$angle.part" "$angle"
fi
[[ $(shasum -a 256 "$angle" | cut -d' ' -f1) == fea89ee72ebb3426ef8fd5ec90db463f9b06beb74ea858a1091bcef5a2e99b73 ]] ||
    { echo 'ANGLE checksum mismatch' >&2; exit 1; }
mkdir -p angle
tar -xzf "$angle" -C angle ./LICENSE ./libEGL.dylib ./libGLESv2.dylib
cmake -S source -B obj -G Ninja -DCMAKE_BUILD_TYPE=Release
mkdir -p obj/asm
for lib in libEGL.dylib libGLESv2.dylib; do
    cp "angle/$lib" "obj/$lib"
    install_name_tool -id "@rpath/$lib" -delete_rpath @executable_path/ "obj/$lib"
    codesign -f -s - "obj/$lib"
    codesign --verify "obj/$lib"
done
nice -n 10 cmake --build obj --parallel "${JOBS:-4}"
nm -gU obj/libart17.dylib | grep ' _ArtletCreateCachedClassLoader$' >/dev/null || {
    echo 'Host ART is missing parallel DEX support' >&2; exit 1;
}
ctest --test-dir obj --output-on-failure
python3 "$src/assemble.py" "$PWD" "$pack"
