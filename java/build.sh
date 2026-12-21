#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT_JAR="${1:-$SCRIPT_DIR/artlet-framework.jar}"
OUT_DIR="$(dirname "$OUT_JAR")"

ANDROID_SDK_ROOT="${ANDROID_SDK_ROOT:-${ANDROID_HOME:-$HOME/Android/Sdk}}"
ANDROID_JAR="${ANDROID_JAR:-$(find "$ANDROID_SDK_ROOT/platforms" -maxdepth 2 -name android.jar 2>/dev/null | sort -V | tail -n 1 || true)}"
D8_BIN="${D8_BIN:-$(find "$ANDROID_SDK_ROOT/build-tools" -maxdepth 2 -name d8 2>/dev/null | sort -V | tail -n 1 || true)}"

if [[ -z "$ANDROID_JAR" || ! -f "$ANDROID_JAR" ]]; then
    echo "Error: android.jar not found under ANDROID_SDK_ROOT=$ANDROID_SDK_ROOT" >&2
    exit 1
fi
if [[ -z "$D8_BIN" || ! -x "$D8_BIN" ]]; then
    echo "Error: d8 not found under ANDROID_SDK_ROOT=$ANDROID_SDK_ROOT" >&2
    exit 1
fi

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

mkdir -p "$TMP_DIR/stubs" "$TMP_DIR/classes" "$OUT_DIR"

COMPILE_CP="$ANDROID_JAR"
D8_LIB_ARGS=(--lib "$ANDROID_JAR")

if [[ -d "$SCRIPT_DIR/compile-stubs" ]]; then
    STUB_SRCS=()
    while IFS= read -r file; do STUB_SRCS+=("$file"); done < <(find "$SCRIPT_DIR/compile-stubs" -name '*.java' | sort)
    if [[ ${#STUB_SRCS[@]} -gt 0 ]]; then
        javac -encoding UTF-8 --release 11 -cp "$ANDROID_JAR" -d "$TMP_DIR/stubs" "${STUB_SRCS[@]}"
        COMPILE_CP="$TMP_DIR/stubs:$ANDROID_JAR"
        D8_LIB_ARGS=(--lib "$TMP_DIR/stubs" --lib "$ANDROID_JAR")
    fi
fi

JAVA_SRCS=()
while IFS= read -r file; do JAVA_SRCS+=("$file"); done < <(find "$SCRIPT_DIR/src" -name '*.java' | sort)
if [[ ${#JAVA_SRCS[@]} -eq 0 ]]; then
    echo "Error: no Java sources found under $SCRIPT_DIR/src" >&2
    exit 1
fi

javac -encoding UTF-8 --release 11 -cp "$COMPILE_CP" -d "$TMP_DIR/classes" "${JAVA_SRCS[@]}"

CLASS_FILES=()
while IFS= read -r file; do CLASS_FILES+=("$file"); done < <(find "$TMP_DIR/classes" -name '*.class' | sort)
"$D8_BIN" "${D8_LIB_ARGS[@]}" --min-api 30 --output "$OUT_JAR" "${CLASS_FILES[@]}"

echo "Built Artlet host framework JAR: $OUT_JAR ($(wc -c < "$OUT_JAR") bytes)"
