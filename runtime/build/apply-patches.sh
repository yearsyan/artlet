#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
AOSP_WORK_DIR="${1:-${AOSP_WORK_DIR:-$HOME/work/artlet-aosp}}"
PATCHES_DIR="$ROOT_DIR/patches"

if [[ ! -d "$AOSP_WORK_DIR" ]]; then
    echo "Error: AOSP work directory not found: $AOSP_WORK_DIR" >&2
    exit 1
fi

map_project_dir() {
    case "$1" in
        art) echo "art" ;;
        build-soong) echo "build/soong" ;;
        external-skia) echo "external/skia" ;;
        frameworks-base) echo "frameworks/base" ;;
        frameworks-native) echo "frameworks/native" ;;
        libcore) echo "libcore" ;;
        *)
            echo "Error: unknown patch group directory: $1" >&2
            return 1
            ;;
    esac
}

applied_count=0
already_count=0

for group_dir in "$PATCHES_DIR"/*; do
    [[ -d "$group_dir" ]] || continue
    group_name="$(basename "$group_dir")"
    mapfile -t patch_files < <(find "$group_dir" -maxdepth 1 -name '*.patch' | sort)
    [[ ${#patch_files[@]} -gt 0 ]] || continue

    rel_proj="$(map_project_dir "$group_name")"
    proj_dir="$AOSP_WORK_DIR/$rel_proj"
    if [[ ! -d "$proj_dir" ]]; then
        echo "Error: target AOSP project not found: $proj_dir" >&2
        exit 1
    fi

    # A later patch can edit files created by an earlier one. Git needs the
    # stack on a single input stream to reverse-check the intermediate states.
    prefix=${#patch_files[@]}
    while (( prefix > 1 )); do
        if cat "${patch_files[@]:0:prefix}" | git -C "$proj_dir" apply --reverse --check - >/dev/null 2>&1; then
            echo "[OK]      already applied: $group_name ($prefix patches)"
            already_count=$((already_count + prefix))
            patch_files=("${patch_files[@]:prefix}")
            break
        fi
        prefix=$((prefix - 1))
    done
    for pf in "${patch_files[@]}"; do
        patch_id="$group_name/$(basename "$pf")"
        if git -C "$proj_dir" apply --reverse --check "$pf" >/dev/null 2>&1; then
            echo "[OK]      already applied: $patch_id"
            already_count=$((already_count + 1))
        elif git -C "$proj_dir" apply --check "$pf" >/dev/null 2>&1; then
            git -C "$proj_dir" apply "$pf"
            echo "[APPLIED] $patch_id"
            applied_count=$((applied_count + 1))
        else
            echo "Error: patch does not apply cleanly and is not already applied: $patch_id" >&2
            exit 1
        fi
    done
done

echo "Artlet patch verification complete (applied=$applied_count, already_present=$already_count)."
