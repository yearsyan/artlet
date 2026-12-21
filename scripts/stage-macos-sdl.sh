#!/bin/bash
# Stage a relocatable, ad-hoc signed CLI and its Homebrew SDL3 dependency.
set -euo pipefail
if [[ $# -lt 2 || $# -gt 4 || $(uname -s) != Darwin ]]; then
  echo "Usage: bash scripts/stage-macos-sdl.sh <cmake-build-dir> <new-bin-dir> [sdl3-prefix] [runtime-pack]" >&2
  exit 2
fi
repo=$(cd "$(dirname "$0")/.." && pwd)
build=$1
dest=$2
pack=
if [[ $# == 4 ]]; then
  pack=$(cd "$4" && pwd)
fi
prefix=${3:-$(brew --prefix sdl3)}
capstone=${CAPSTONE_PREFIX:-$(brew --prefix capstone)}
sdl=libSDL3.0.dylib
linked=$(otool -L "$build/artlet" | awk '/\/libSDL3\.0\.dylib / {print $1}')
if [[ -z $linked || ! "$linked" -ef "$prefix/lib/$sdl" ]]; then
  echo "The executable must link to the supplied SDL3 installation." >&2
  exit 1
fi
mkdir "$dest"
cp -p "$build"/{artlet,artlet-framework.jar,libartlet_gfx.dylib,libartlet_nb.dylib,libstats_jni.dylib,librs_jni.dylib,libaudioeffect_jni.dylib,libmedia_jni.dylib,libsoundpool.dylib,libframework-connectivity-jni.dylib,libframework-connectivity-tiramisu-jni.dylib} "$dest/"
cp -p "$prefix/lib/$sdl" "$dest/"
cp "$prefix/LICENSE.txt" "$dest/SDL3-LICENSE.txt"
cp "$capstone/LICENSE.TXT" "$dest/Capstone-LICENSE.txt"
if [[ -d "$build/audio-licenses" ]]; then
  cp -R "$build/audio-licenses" "$dest/"
fi
cp "$repo"/{LICENSE,NOTICE} "$dest/"
if [[ -s "$capstone/LICENSE_LLVM.TXT" ]]; then
  cp "$capstone/LICENSE_LLVM.TXT" "$dest/Capstone-LLVM-LICENSE.txt"
fi
cd "$dest"
chmod u+w artlet "$sdl"
install_name_tool -id "@executable_path/$sdl" "$sdl"
install_name_tool -change "$linked" "@executable_path/$sdl" artlet
# Keep the executable relocatable even when CMake adds absolute search paths.
while IFS= read -r path; do
  if [[ "$path" == /* ]]; then
    install_name_tool -delete_rpath "$path" artlet
  fi
done < <(otool -l artlet | awk '/cmd LC_RPATH/ {getline; getline; sub(/^.*path /, ""); sub(/ \(offset .*/, ""); print}')
for file in *.dylib artlet; do
  codesign --force --sign - "$file"
  codesign --verify --strict "$file"
  if otool -L "$file" | tail -n +2 | grep -Ev '^[[:space:]]+(@(rpath|executable_path|loader_path)/|/usr/lib/|/System/Library/)' ; then
    echo "Non-system absolute dependency in $file" >&2
    exit 1
  fi
done
# Loading before the last signing/copy step would check different files.
# For redistribution, run prepare on the destination Mac after installation.
if [[ ${ARTLET_PREPARE_MACOS:-1} != 0 ]]; then
  if [[ -n $pack ]]; then
    ./artlet prepare --runtime-pack "$pack"
  else
    ./artlet prepare
  fi
fi
