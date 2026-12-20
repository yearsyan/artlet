#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
CONF_FILE="${1:-$ROOT_DIR/manifests/android-17.0.0_r2.conf}"

# shellcheck source=/dev/null
source "$CONF_FILE"

AOSP_MIRROR="${AOSP_MIRROR:-https://android.googlesource.com/platform/manifest}"
AOSP_WORK_DIR="${AOSP_WORK_DIR:-$HOME/work/artlet-aosp}"
SYNC_JOBS="${SYNC_JOBS:-8}"
REPO_BIN="${REPO_BIN:-$(command -v repo || echo "$HOME/.local/bin/repo")}"
if [[ -n "${REPO_URL:-}" ]]; then
    export REPO_URL
fi

if [[ ! -x "$REPO_BIN" ]]; then
    echo "Error: 'repo' tool not found. Install git-repo to \$HOME/.local/bin/repo or set REPO_BIN." >&2
    exit 1
fi

mkdir -p "$AOSP_WORK_DIR"
FS_TYPE="$(stat -f -c %T "$AOSP_WORK_DIR" 2>/dev/null || echo unknown)"
if [[ "$FS_TYPE" == "v9fs" || "$FS_TYPE" == "9p" || "$FS_TYPE" == "fuseblk" ]]; then
    echo "Warning: $AOSP_WORK_DIR is on filesystem '$FS_TYPE'. Use native Linux ext4 for AOSP builds." >&2
fi

cd "$AOSP_WORK_DIR"
echo "Initializing AOSP manifest: tag=$AOSP_TAG groups=$REPO_GROUPS"
"$REPO_BIN" init \
    -u "$AOSP_MIRROR" \
    -b "$AOSP_TAG" \
    -g "$REPO_GROUPS" \
    --depth=1 \
    --no-clone-bundle

echo "Syncing current branch with $SYNC_JOBS jobs..."
"$REPO_BIN" sync -c --no-tags --no-clone-bundle -j"$SYNC_JOBS"
echo "AOSP sync complete at: $AOSP_WORK_DIR"
