#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
CONF_FILE="${1:-$ROOT_DIR/manifests/android-17.0.0_r2.conf}"

# shellcheck source=/dev/null
source "$CONF_FILE"

AOSP_WORK_DIR="${AOSP_WORK_DIR:-$HOME/work/artlet-aosp}"
BUILD_JOBS="${BUILD_JOBS:-24}"
LUNCH_TARGET="${LUNCH_TARGET:-module_x86_64only-trunk_staging-eng}"

if [[ ! -f "$AOSP_WORK_DIR/build/envsetup.sh" ]]; then
    echo "Error: AOSP checkout not found in $AOSP_WORK_DIR. Run sync-aosp.sh first." >&2
    exit 1
fi

if [[ "${SKIP_PATCHES:-0}" != "1" ]]; then
    bash "$SCRIPT_DIR/apply-patches.sh" "$AOSP_WORK_DIR"
fi

cd "$AOSP_WORK_DIR"
set +u
# shellcheck source=/dev/null
source build/envsetup.sh
lunch "$LUNCH_TARGET"
set -u

echo "Building minimal Artlet host runtime targets (-j$BUILD_JOBS):"
printf '  - %s\n' "${HOST_BUILD_TARGETS[@]}"
ALLOW_MISSING_DEPENDENCIES=true m -j"$BUILD_JOBS" "${HOST_BUILD_TARGETS[@]}"
echo "Host runtime build completed."
