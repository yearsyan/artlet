#!/usr/bin/env bash
# Download and install the latest Artlet CLI and a compatible (same MAJOR.MINOR)
# Runtime Pack from GitHub Releases into a self-contained directory.
set -euo pipefail

REPO="${ARTLET_REPO:-yearsyan/artlet}"
INSTALL_DIR="${ARTLET_INSTALL_DIR:-$HOME/.local/share/artlet}"
BIN_DIR="${ARTLET_BIN_DIR:-$HOME/.local/bin}"
TARGET_VERSION="${ARTLET_VERSION:-}"
CREATE_SYMLINK=1
INSTALL_CLI=1
INSTALL_RUNTIME=1
FORCE=0

usage() {
    cat <<'EOF'
Usage: install.sh [options]

Options:
  --repo <owner/repo>   GitHub repository (default: $ARTLET_REPO or yearsyan/artlet)
  --version <x.y[.z]>   Target version or MAJOR.MINOR series (default: latest release)
  --dir <path>          Installation directory (default: ~/.local/share/artlet)
  --bin-dir <path>      Symlink directory for `artlet` (default: ~/.local/bin)
  --no-symlink          Do not create a symlink in --bin-dir
  --cli-only            Download and install the CLI archive only
  --runtime-only        Download and install a compatible Runtime Pack only
  --force               Reinstall Runtime Pack even if a compatible x.y.* pack exists
  -h, --help            Show this help message
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --repo) REPO="${2:?--repo requires owner/repo}"; shift 2 ;;
        --version) TARGET_VERSION="${2:?--version requires a value}"; shift 2 ;;
        --dir) INSTALL_DIR="${2:?--dir requires a path}"; shift 2 ;;
        --bin-dir) BIN_DIR="${2:?--bin-dir requires a path}"; shift 2 ;;
        --no-symlink) CREATE_SYMLINK=0; shift ;;
        --cli-only) INSTALL_CLI=1; INSTALL_RUNTIME=0; shift ;;
        --runtime-only) INSTALL_CLI=0; INSTALL_RUNTIME=1; shift ;;
        --force) FORCE=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) echo "Error: unknown option '$1'" >&2; usage >&2; exit 2 ;;
    esac
done

if [[ "$INSTALL_CLI" -eq 0 && "$INSTALL_RUNTIME" -eq 0 ]]; then
    echo "Error: nothing to install." >&2
    exit 2
fi

for cmd in curl tar python3; do
    if ! command -v "$cmd" >/dev/null 2>&1; then
        echo "Error: required tool '$cmd' not found in PATH." >&2
        exit 1
    fi
done

OS_NAME="$(uname -s)"
ARCH_NAME="$(uname -m)"
case "${OS_NAME}:${ARCH_NAME}" in
    Linux:x86_64)
        HOST_OS="linux"
        EXPECTED_HOST_ABI="linux-x86_64"
        ;;
    Darwin:arm64)
        HOST_OS="macos"
        EXPECTED_HOST_ABI="darwin-arm64"
        ;;
    *)
        echo "Error: unsupported platform '${OS_NAME} ${ARCH_NAME}' (supported: Linux x86_64, macOS arm64)." >&2
        exit 1
        ;;
esac

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/artlet-install.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

API_URL="https://api.github.com/repos/${REPO}/releases?per_page=100"
AUTH_TOKEN="${GITHUB_TOKEN:-${GH_TOKEN:-}}"
CURL_HEADERS=(-H "Accept: application/vnd.github+json" -H "X-GitHub-Api-Version: 2022-11-28")
if [[ -n "$AUTH_TOKEN" ]]; then
    CURL_HEADERS+=(-H "Authorization: Bearer ${AUTH_TOKEN}")
fi

echo "==> Fetching release metadata from github.com/${REPO}..."
RELEASES_JSON="$TMP_DIR/releases.json"
curl -fsSL "${CURL_HEADERS[@]}" "$API_URL" -o "$RELEASES_JSON"

INSTALL_DIR="$(python3 -c 'import os,sys; print(os.path.abspath(os.path.expanduser(sys.argv[1])))' "$INSTALL_DIR")"
PLAN_JSON="$TMP_DIR/plan.json"

python3 - "$RELEASES_JSON" "$HOST_OS" "$EXPECTED_HOST_ABI" "$TARGET_VERSION" \
    "$INSTALL_DIR" "$INSTALL_CLI" "$INSTALL_RUNTIME" "$FORCE" "$PLAN_JSON" <<'PY'
import json
import pathlib
import re
import sys

(
    releases_path,
    host_os,
    expected_abi,
    requested_ver,
    install_dir_str,
    want_cli_s,
    want_rt_s,
    force_s,
    out_plan,
) = sys.argv[1:]

want_cli = want_cli_s == "1"
want_rt = want_rt_s == "1"
force = force_s == "1"
install_dir = pathlib.Path(install_dir_str)

releases = json.loads(pathlib.Path(releases_path).read_text(encoding="utf-8"))
if not isinstance(releases, list):
    sys.exit("Error: unexpected response from GitHub Releases API.")

if host_os == "linux":
    plat_re = r"linux-x86_64"
else:
    plat_re = r"(?:macos|darwin)-arm64"

cli_asset_re = re.compile(
    rf"^artlet-(?!runtime-)v?(\d+\.\d+\.\d+)(?:-[A-Za-z0-9._]+)?-{plat_re}\.tar\.(?:gz|zst|xz)$"
)
rt_asset_re = re.compile(
    rf"^(?:artlet-runtime|runtime-pack)-(?:[A-Za-z0-9._]*?-)?v?(\d+\.\d+\.\d+)(?:-[A-Za-z0-9._]+)?-{plat_re}\.tar\.(?:gz|zst|xz)$"
)
rt_fallback_re = re.compile(
    rf"^(?:artlet-runtime|runtime-pack)-[^/]*-{plat_re}\.tar\.(?:gz|zst|xz)$"
)
semver_re = re.compile(r"(?:^|[^0-9])v?(\d+)\.(\d+)\.(\d+)(?:$|[^0-9])")


def parse_semver(text: str):
    m = semver_re.search(text or "")
    return (int(m.group(1)), int(m.group(2)), int(m.group(3))) if m else None


def find_checksum_urls(assets: list[dict], target_name: str) -> list[str]:
    urls = []
    for a in assets:
        n = a.get("name", "")
        if n in (f"{target_name}.sha256", "SHA256SUMS.txt", "sha256sums.txt"):
            u = a.get("browser_download_url")
            if u:
                urls.append(u)
    return urls


cli_candidates = []
rt_candidates = []

for rel in releases:
    if rel.get("draft") or rel.get("prerelease"):
        continue
    tag = rel.get("tag_name", "")
    tag_ver = parse_semver(tag)
    assets = rel.get("assets") or []
    for asset in assets:
        name = asset.get("name", "")
        url = asset.get("browser_download_url", "")
        if not name or not url:
            continue
        m_cli = cli_asset_re.match(name)
        if m_cli and not tag.startswith("runtime-"):
            ver = tuple(int(x) for x in m_cli.group(1).split("."))
            cli_candidates.append({
                "ver": ver,
                "ver_str": ".".join(map(str, ver)),
                "mm": (ver[0], ver[1]),
                "tag": tag,
                "name": name,
                "url": url,
                "checksums": find_checksum_urls(assets, name),
            })
            continue
        m_rt = rt_asset_re.match(name)
        ver = tuple(int(x) for x in m_rt.group(1).split(".")) if m_rt else (tag_ver if rt_fallback_re.match(name) else None)
        if ver is not None:
            rt_candidates.append({
                "ver": ver,
                "ver_str": ".".join(map(str, ver)),
                "mm": (ver[0], ver[1]),
                "tag": tag,
                "name": name,
                "url": url,
                "checksums": find_checksum_urls(assets, name),
            })

cli_candidates.sort(key=lambda c: c["ver"], reverse=True)
rt_candidates.sort(key=lambda c: c["ver"], reverse=True)

req = requested_ver.strip().lstrip("vV")
req_exact = None
req_mm = None
if req:
    parts = req.split(".")
    if len(parts) == 3 and all(p.isdigit() for p in parts):
        req_exact = (int(parts[0]), int(parts[1]), int(parts[2]))
        req_mm = (req_exact[0], req_exact[1])
    elif len(parts) == 2 and all(p.isdigit() for p in parts):
        req_mm = (int(parts[0]), int(parts[1]))
    else:
        sys.exit(f"Error: invalid --version '{requested_ver}' (expected x.y.z or x.y).")

selected_cli = None
target_mm = req_mm

if want_cli:
    for c in cli_candidates:
        if req_exact and c["ver"] != req_exact:
            continue
        if req_mm and c["mm"] != req_mm:
            continue
        selected_cli = c
        break
    if not selected_cli:
        label = f" matching '{requested_ver}'" if requested_ver else ""
        sys.exit(f"Error: no published Artlet CLI release found for {host_os}{label}.")
    target_mm = selected_cli["mm"]
elif target_mm is None:
    # --runtime-only without --version: infer MAJOR.MINOR from installed CLI or latest release.
    installed_cli = install_dir / "artlet"
    if installed_cli.is_file():
        try:
            import subprocess
            out = subprocess.check_output([str(installed_cli), "--version"], text=True, timeout=5)
            iver = parse_semver(out)
            if iver:
                target_mm = (iver[0], iver[1])
        except Exception:
            pass
    if target_mm is None:
        if cli_candidates:
            target_mm = cli_candidates[0]["mm"]
        elif rt_candidates:
            target_mm = rt_candidates[0]["mm"]
        else:
            sys.exit("Error: no published releases found.")

selected_rt = None
skip_rt_reason = ""
if want_rt:
    # Check whether an already installed Runtime Pack has a matching MAJOR.MINOR.
    manifest_file = install_dir / "runtime/manifest.json"
    if not force and manifest_file.is_file():
        try:
            mdata = json.loads(manifest_file.read_text(encoding="utf-8"))
            installed_ver = parse_semver(str(mdata.get("artletVersion", "")))
            if (
                installed_ver
                and (installed_ver[0], installed_ver[1]) == target_mm
                and mdata.get("hostAbi") == expected_abi
            ):
                skip_rt_reason = (
                    f"Installed Runtime Pack {installed_ver[0]}.{installed_ver[1]}.{installed_ver[2]} "
                    f"is already compatible with series {target_mm[0]}.{target_mm[1]}.x (pass --force to reinstall)."
                )
        except (OSError, ValueError):
            pass

    if not skip_rt_reason:
        for r in rt_candidates:
            # CLI and Runtime Pack are mutually compatible whenever MAJOR.MINOR (x.y) matches.
            if r["mm"] == target_mm:
                selected_rt = r
                break
        if not selected_rt:
            sys.exit(
                f"Error: no compatible Runtime Pack found for series {target_mm[0]}.{target_mm[1]}.x "
                f"({expected_abi})."
            )

plan = {
    "series": f"{target_mm[0]}.{target_mm[1]}",
    "cli": selected_cli,
    "runtime": selected_rt,
    "skip_runtime_reason": skip_rt_reason,
}
pathlib.Path(out_plan).write_text(json.dumps(plan, indent=2), encoding="utf-8")
PY

download_and_verify() {
    local kind="$1"
    local dest_archive="$2"
    python3 - "$PLAN_JSON" "$kind" "$TMP_DIR" "$dest_archive" <<'PY'
import hashlib
import json
import pathlib
import subprocess
import sys

plan_path, kind, tmp_str, dest_str = sys.argv[1:]
item = json.loads(pathlib.Path(plan_path).read_text(encoding="utf-8"))[kind]
tmp_dir = pathlib.Path(tmp_str)
dest = pathlib.Path(dest_str)

print(f"==> Downloading {item['name']} (from {item['tag']})...")
subprocess.run(["curl", "-fL", "--retry", "3", item["url"], "-o", str(dest)], check=True)

expected_sha = None
for idx, c_url in enumerate(item.get("checksums") or []):
    csum_file = tmp_dir / f"{kind}-sum-{idx}.txt"
    r = subprocess.run(["curl", "-fsSL", c_url, "-o", str(csum_file)])
    if r.returncode != 0:
        continue
    for line in csum_file.read_text(encoding="utf-8", errors="ignore").splitlines():
        parts = line.strip().split()
        if not parts:
            continue
        if len(parts) == 1 and len(parts[0]) == 64:
            expected_sha = parts[0].lower()
            break
        if len(parts) >= 2 and parts[-1].lstrip("*") == item["name"]:
            expected_sha = parts[0].lower()
            break
    if expected_sha:
        break

if expected_sha:
    h = hashlib.sha256()
    with dest.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    actual_sha = h.hexdigest().lower()
    if actual_sha != expected_sha:
        sys.exit(f"Error: SHA-256 mismatch for {item['name']} (expected {expected_sha}, got {actual_sha}).")
    print(f"    Verified SHA-256: {actual_sha}")
PY
}

extract_tarball() {
    local archive="$1"
    local out_dir="$2"
    mkdir -p "$out_dir"
    case "$archive" in
        *.tar.zst) tar --zstd -xf "$archive" -C "$out_dir" ;;
        *.tar.xz)  tar -xJf "$archive" -C "$out_dir" ;;
        *)         tar -xzf "$archive" -C "$out_dir" ;;
    esac
}

mkdir -p "$INSTALL_DIR"

HAS_CLI="$(python3 -c 'import json,sys; print(1 if json.load(open(sys.argv[1]))["cli"] else 0)' "$PLAN_JSON")"
HAS_RT="$(python3 -c 'import json,sys; print(1 if json.load(open(sys.argv[1]))["runtime"] else 0)' "$PLAN_JSON")"
SKIP_RT_MSG="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["skip_runtime_reason"])' "$PLAN_JSON")"

if [[ "$HAS_CLI" -eq 1 ]]; then
    CLI_NAME="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["cli"]["name"])' "$PLAN_JSON")"
    CLI_ARCHIVE="$TMP_DIR/$CLI_NAME"
    download_and_verify cli "$CLI_ARCHIVE"

    CLI_STAGE="$TMP_DIR/cli-extract"
    extract_tarball "$CLI_ARCHIVE" "$CLI_STAGE"
    CLI_SRC="$(python3 - "$CLI_STAGE" <<'PY'
import pathlib, sys
stage = pathlib.Path(sys.argv[1])
if (stage / "artlet").is_file():
    print(stage)
else:
    hits = [p.parent for p in stage.rglob("artlet") if p.is_file()]
    if not hits:
        sys.exit("Error: 'artlet' binary not found in CLI archive.")
    print(hits[0])
PY
)"
    # Copy CLI files into INSTALL_DIR while preserving existing runtime/ and plugins/ directories.
    cp -RPp "$CLI_SRC"/. "$INSTALL_DIR"/
    chmod +x "$INSTALL_DIR/artlet"
fi

if [[ -n "$SKIP_RT_MSG" ]]; then
    echo "==> $SKIP_RT_MSG"
elif [[ "$HAS_RT" -eq 1 ]]; then
    RT_NAME="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["runtime"]["name"])' "$PLAN_JSON")"
    RT_ARCHIVE="$TMP_DIR/$RT_NAME"
    download_and_verify runtime "$RT_ARCHIVE"

    RT_STAGE="$TMP_DIR/rt-extract"
    extract_tarball "$RT_ARCHIVE" "$RT_STAGE"
    RT_SRC="$(python3 - "$RT_STAGE" <<'PY'
import pathlib, sys
stage = pathlib.Path(sys.argv[1])
if (stage / "manifest.json").is_file():
    print(stage)
else:
    hits = [p.parent for p in stage.rglob("manifest.json") if p.is_file() and (p.parent / "lib64").is_dir()]
    if not hits:
        sys.exit("Error: valid Runtime Pack 'manifest.json' not found in archive.")
    print(hits[0])
PY
)"
    RT_STAGED_DEST="$INSTALL_DIR/.runtime.new.$$"
    rm -rf "$RT_STAGED_DEST"
    mv "$RT_SRC" "$RT_STAGED_DEST"
    rm -rf "$INSTALL_DIR/runtime"
    mv "$RT_STAGED_DEST" "$INSTALL_DIR/runtime"
fi

if [[ "$OS_NAME" == "Darwin" ]]; then
    xattr -dr com.apple.quarantine "$INSTALL_DIR" 2>/dev/null || true
    if [[ -x "$INSTALL_DIR/artlet" && -f "$INSTALL_DIR/runtime/manifest.json" ]]; then
        "$INSTALL_DIR/artlet" prepare --runtime-pack "$INSTALL_DIR/runtime"
    elif [[ -x "$INSTALL_DIR/artlet" ]]; then
        "$INSTALL_DIR/artlet" prepare
    fi
fi

if [[ "$CREATE_SYMLINK" -eq 1 && -x "$INSTALL_DIR/artlet" ]]; then
    BIN_DIR="$(python3 -c 'import os,sys; print(os.path.abspath(os.path.expanduser(sys.argv[1])))' "$BIN_DIR")"
    mkdir -p "$BIN_DIR"
    ln -sfn "$INSTALL_DIR/artlet" "$BIN_DIR/artlet"
    echo "==> Installed Artlet to $INSTALL_DIR (linked $BIN_DIR/artlet)"
    case ":${PATH:-}:" in
        *":$BIN_DIR:"*) ;;
        *) echo "    Note: add '$BIN_DIR' to your PATH to invoke 'artlet' directly." ;;
    esac
else
    echo "==> Installed Artlet to $INSTALL_DIR"
fi
