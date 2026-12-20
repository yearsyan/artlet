#!/bin/bash
set -eu
clang=$(xcrun --find clang)
gen=${1:-out}
for stem in jni_entrypoints_arm64 native_entrypoints_arm64 memcmp16_arm64 quick_entrypoints_arm64; do
    file="$gen/asm/$stem.S"
    python3 ref/tools/build/prepare_apple_asm.py --clang "$clang" \
      --source "aosp/art/runtime/arch/arm64/$stem.S" --output "$file" \
      --define ART_DEFAULT_GC_TYPE_IS_SS=1 --define NDEBUG --define ART_PAGE_SIZE_AGNOSTIC=1 \
      --include "$gen" --include aosp/art/runtime --include aosp/art/libartbase
    python3 finish_asm.py "$file"
    "$clang" -arch arm64 -c "$file" -o "$gen/asm/$stem.o"
    file "$gen/asm/$stem.o"
done
