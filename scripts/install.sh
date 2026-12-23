#!/usr/bin/env bash
# Download and install Artlet CLI, compatible Runtime Pack, and optional
# WebView CEF plugin from GitHub Releases into a self-contained directory.
#
# Resolves components from the static release-manifest.json asset (no GitHub
# API rate limits), with automatic fallback to the GitHub Releases API for
# older releases that predate release-manifest.json.
set -euo pipefail

REPO="${ARTLET_REPO:-yearsyan/artlet}"
INSTALL_DIR="${ARTLET_INSTALL_DIR:-$HOME/.local/share/artlet}"
BIN_DIR="${ARTLET_BIN_DIR:-$HOME/.local/bin}"
TARGET_VERSION="${ARTLET_VERSION:-}"
MANIFEST_SOURCE="${ARTLET_MANIFEST_URL:-}"
CREATE_SYMLINK=1
FORCE=0
ONLY_MODE=""
CLI_WITH_WEBVIEW=""

parse_env_bool() {
    local val
    val="$(printf '%s' "${1:-}" | tr '[:upper:]' '[:lower:]')"
    case "$val" in
        1|true|yes|on) echo 1 ;;
        0|false|no|off|"") echo 0 ;;
        *)
            echo "Error: invalid boolean value '$1' for ARTLET_WITH_WEBVIEW (expected 0/1/true/false)." >&2
            exit 2
            ;;
    esac
}

ENV_WITH_WEBVIEW="$(parse_env_bool "${ARTLET_WITH_WEBVIEW:-}")"

usage() {
    cat <<'EOF'
Usage: install.sh [options]

Options:
  --repo <owner/repo>   GitHub repository (default: $ARTLET_REPO or yearsyan/artlet)
  --version <x.y[.z]>   Target version or MAJOR.MINOR series (default: latest release)
  --dir <path>          Installation directory (default: ~/.local/share/artlet)
  --bin-dir <path>      Symlink directory for `artlet` (default: ~/.local/bin)
  --manifest <url|path> Explicit release-manifest.json URL or local file path
  --no-symlink          Do not create a symlink in --bin-dir
  --cli-only            Download and install/update the CLI archive only
  --runtime-only        Download and install/update a compatible Runtime Pack only
  --with-webview        Also install/update the optional CEF WebView plugin (env ARTLET_WITH_WEBVIEW=1)
  --webview-only        Download and install/update the CEF WebView plugin only
  --force               Reinstall selected components even if already up to date
  -h, --help            Show this help message
EOF
}

set_only_mode() {
    local mode="$1"
    if [[ -n "$ONLY_MODE" && "$ONLY_MODE" != "$mode" ]]; then
        echo "Error: --${ONLY_MODE}-only cannot be combined with --${mode}-only." >&2
        exit 2
    fi
    ONLY_MODE="$mode"
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --repo) REPO="${2:?--repo requires owner/repo}"; shift 2 ;;
        --repo=*) REPO="${1#*=}"; shift ;;
        --version) TARGET_VERSION="${2:?--version requires a value}"; shift 2 ;;
        --version=*) TARGET_VERSION="${1#*=}"; shift ;;
        --dir) INSTALL_DIR="${2:?--dir requires a path}"; shift 2 ;;
        --dir=*) INSTALL_DIR="${1#*=}"; shift ;;
        --bin-dir) BIN_DIR="${2:?--bin-dir requires a path}"; shift 2 ;;
        --bin-dir=*) BIN_DIR="${1#*=}"; shift ;;
        --manifest) MANIFEST_SOURCE="${2:?--manifest requires a URL or file path}"; shift 2 ;;
        --manifest=*) MANIFEST_SOURCE="${1#*=}"; shift ;;
        --no-symlink) CREATE_SYMLINK=0; shift ;;
        --cli-only) set_only_mode "cli"; shift ;;
        --runtime-only) set_only_mode "runtime"; shift ;;
        --webview-only) set_only_mode "webview"; shift ;;
        --with-webview) CLI_WITH_WEBVIEW=1; shift ;;
        --force) FORCE=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) echo "Error: unknown option '$1'" >&2; usage >&2; exit 2 ;;
    esac
done

if [[ -n "$ONLY_MODE" && "$ONLY_MODE" != "webview" && "$CLI_WITH_WEBVIEW" == "1" ]]; then
    echo "Error: --${ONLY_MODE}-only cannot be combined with --with-webview." >&2
    exit 2
fi

case "$ONLY_MODE" in
    cli)
        INSTALL_CLI=1
        INSTALL_RUNTIME=0
        INSTALL_WEBVIEW=0
        ;;
    runtime)
        INSTALL_CLI=0
        INSTALL_RUNTIME=1
        INSTALL_WEBVIEW=0
        ;;
    webview)
        INSTALL_CLI=0
        INSTALL_RUNTIME=0
        INSTALL_WEBVIEW=1
        ;;
    "")
        INSTALL_CLI=1
        INSTALL_RUNTIME=1
        if [[ -n "$CLI_WITH_WEBVIEW" ]]; then
            INSTALL_WEBVIEW=1
        else
            INSTALL_WEBVIEW="$ENV_WITH_WEBVIEW"
        fi
        ;;
esac

if [[ "$INSTALL_CLI" -eq 0 && "$INSTALL_RUNTIME" -eq 0 && "$INSTALL_WEBVIEW" -eq 0 ]]; then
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

INSTALL_DIR="$(python3 -c 'import os,sys; print(os.path.abspath(os.path.expanduser(sys.argv[1])))' "$INSTALL_DIR")"
MANIFEST_JSON="$TMP_DIR/release-manifest.json"
RELEASES_JSON="$TMP_DIR/releases.json"
PLAN_JSON="$TMP_DIR/plan.json"
USE_MANIFEST=0

REQ_CLEAN="${TARGET_VERSION#v}"
REQ_CLEAN="${REQ_CLEAN#V}"
REQ_KIND="latest"
if [[ -n "$REQ_CLEAN" ]]; then
    if [[ "$REQ_CLEAN" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
        REQ_KIND="exact"
    elif [[ "$REQ_CLEAN" =~ ^[0-9]+\.[0-9]+$ ]]; then
        REQ_KIND="series"
    else
        echo "Error: invalid --version '${TARGET_VERSION}' (expected x.y.z or x.y)." >&2
        exit 2
    fi
elif [[ "$INSTALL_CLI" -eq 0 && -z "$MANIFEST_SOURCE" && -x "$INSTALL_DIR/artlet" ]]; then
    # For --runtime-only / --webview-only without --version, honor the installed CLI's MAJOR.MINOR series.
    INSTALLED_SERIES="$(python3 - "$INSTALL_DIR/artlet" <<'PY'
import re, subprocess, sys
try:
    out = subprocess.check_output([sys.argv[1], "--version"], text=True, timeout=5)
    m = re.search(r"(?:^|[^0-9])v?(\d+)\.(\d+)\.(\d+)(?:$|[^0-9])", out)
    if m:
        print(f"{m.group(1)}.{m.group(2)}")
except Exception:
    pass
PY
)"
    if [[ -n "$INSTALLED_SERIES" ]]; then
        REQ_CLEAN="$INSTALLED_SERIES"
        REQ_KIND="series"
    fi
fi

if [[ -n "$MANIFEST_SOURCE" ]]; then
    echo "==> Loading release manifest from ${MANIFEST_SOURCE}..."
    if [[ "$MANIFEST_SOURCE" =~ ^(https?|file):// ]]; then
        curl -fsSL --retry 2 "$MANIFEST_SOURCE" -o "$MANIFEST_JSON"
    else
        LOCAL_MANIFEST="$(python3 -c 'import os,sys; print(os.path.abspath(os.path.expanduser(sys.argv[1])))' "$MANIFEST_SOURCE")"
        if [[ ! -f "$LOCAL_MANIFEST" ]]; then
            echo "Error: manifest file not found: $LOCAL_MANIFEST" >&2
            exit 1
        fi
        cp "$LOCAL_MANIFEST" "$MANIFEST_JSON"
    fi
    USE_MANIFEST=1
else
    MANIFEST_URL=""
    if [[ "$REQ_KIND" == "exact" ]]; then
        MANIFEST_URL="https://github.com/${REPO}/releases/download/v${REQ_CLEAN}/release-manifest.json"
    else
        MANIFEST_URL="https://github.com/${REPO}/releases/latest/download/release-manifest.json"
    fi

    echo "==> Fetching release manifest from github.com/${REPO}..."
    if curl -fsSL --retry 2 "$MANIFEST_URL" -o "$MANIFEST_JSON" 2>/dev/null; then
        if python3 - "$MANIFEST_JSON" "$REQ_KIND" "$REQ_CLEAN" <<'PY'
import json, pathlib, sys
path, req_kind, req_clean = sys.argv[1:]
try:
    data = json.loads(pathlib.Path(path).read_text(encoding="utf-8"))
except Exception:
    sys.exit(1)
if not isinstance(data, dict) or data.get("schemaVersion") != 1:
    sys.exit(1)
if req_kind == "series" and data.get("series") != req_clean:
    sys.exit(1)
if req_kind == "exact" and data.get("version") != req_clean:
    sys.exit(1)
PY
        then
            USE_MANIFEST=1
        else
            rm -f "$MANIFEST_JSON"
        fi
    fi
fi

if [[ "$USE_MANIFEST" -eq 0 ]]; then
    echo "==> Release manifest unavailable for requested target; falling back to GitHub Releases API..."
    API_URL="https://api.github.com/repos/${REPO}/releases?per_page=100"
    AUTH_TOKEN="${GITHUB_TOKEN:-${GH_TOKEN:-}}"
    CURL_HEADERS=(-H "Accept: application/vnd.github+json" -H "X-GitHub-Api-Version: 2022-11-28")
    if [[ -n "$AUTH_TOKEN" ]]; then
        CURL_HEADERS+=(-H "Authorization: Bearer ${AUTH_TOKEN}")
    fi
    if ! curl -fsSL "${CURL_HEADERS[@]}" "$API_URL" -o "$RELEASES_JSON"; then
        echo "Error: failed to fetch release metadata from ${API_URL}." >&2
        echo "       If you hit a GitHub API 403 rate limit, set GITHUB_TOKEN or GH_TOKEN, or install a release that ships release-manifest.json." >&2
        exit 1
    fi
fi

python3 - "$USE_MANIFEST" "$MANIFEST_JSON" "$RELEASES_JSON" "$HOST_OS" "$EXPECTED_HOST_ABI" \
    "$TARGET_VERSION" "$INSTALL_DIR" "$INSTALL_CLI" "$INSTALL_RUNTIME" "$INSTALL_WEBVIEW" \
    "$FORCE" "$PLAN_JSON" <<'PY'
import json
import pathlib
import re
import subprocess
import sys

(
    use_manifest_s,
    manifest_path,
    releases_path,
    host_os,
    expected_abi,
    requested_ver,
    install_dir_str,
    want_cli_s,
    want_rt_s,
    want_wv_s,
    force_s,
    out_plan,
) = sys.argv[1:]

use_manifest = use_manifest_s == "1"
want_cli = want_cli_s == "1"
want_rt = want_rt_s == "1"
want_wv = want_wv_s == "1"
force = force_s == "1"
install_dir = pathlib.Path(install_dir_str)

semver_re = re.compile(r"(?:^|[^0-9])v?(\d+)\.(\d+)\.(\d+)(?:$|[^0-9])")


def parse_semver(text: str):
    m = semver_re.search(text or "")
    return (int(m.group(1)), int(m.group(2)), int(m.group(3))) if m else None


def fmt_ver(ver) -> str:
    return f"{ver[0]}.{ver[1]}.{ver[2]}" if ver else "unknown"


def load_installed_state() -> dict:
    state_file = install_dir / ".artlet-installed.json"
    if not state_file.is_file():
        return {}
    try:
        data = json.loads(state_file.read_text(encoding="utf-8"))
        return data if isinstance(data, dict) else {}
    except (OSError, ValueError):
        return {}


def detect_installed_cli_ver():
    installed_cli = install_dir / "artlet"
    if not installed_cli.is_file():
        return None
    try:
        out = subprocess.check_output([str(installed_cli), "--version"], text=True, timeout=5)
        return parse_semver(out)
    except Exception:
        return None


def detect_installed_runtime():
    manifest_file = install_dir / "runtime" / "manifest.json"
    if not manifest_file.is_file():
        return None, None
    try:
        mdata = json.loads(manifest_file.read_text(encoding="utf-8"))
        return parse_semver(str(mdata.get("artletVersion", ""))), mdata.get("hostAbi")
    except (OSError, ValueError):
        return None, None


installed_state = load_installed_state()
installed_cli_ver = detect_installed_cli_ver()
installed_rt_ver, installed_rt_abi = detect_installed_runtime()
installed_wv_present = (
    (install_dir / "plugins" / "webview-cef" / "manifest.json").is_file()
    and (install_dir / "plugins" / "webview-cef" / "engine.jar").is_file()
)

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

cli_item = None
rt_item = None
wv_item = None
target_mm = req_mm

if use_manifest:
    mdata = json.loads(pathlib.Path(manifest_path).read_text(encoding="utf-8"))
    if mdata.get("schemaVersion") != 1:
        sys.exit(f"Error: unsupported release-manifest schemaVersion: {mdata.get('schemaVersion')!r}")

    m_series = str(mdata.get("series", ""))
    sparts = m_series.split(".")
    if len(sparts) == 2 and all(p.isdigit() for p in sparts):
        manifest_mm = (int(sparts[0]), int(sparts[1]))
    else:
        mv = parse_semver(str(mdata.get("version", "")))
        manifest_mm = (mv[0], mv[1]) if mv else None

    if target_mm is None:
        target_mm = manifest_mm
    elif manifest_mm is not None and target_mm != manifest_mm:
        sys.exit(
            f"Error: release manifest series ({m_series}) does not match requested series "
            f"({target_mm[0]}.{target_mm[1]})."
        )

    def normalize_manifest_entry(raw, extra=None):
        if not isinstance(raw, dict):
            return None
        ver = parse_semver(str(raw.get("version", "")))
        out = {
            "ver": list(ver) if ver else None,
            "ver_str": fmt_ver(ver) if ver else str(raw.get("version", "")),
            "tag": str(raw.get("tag", mdata.get("tag", ""))),
            "name": str(raw.get("name", "")),
            "url": str(raw.get("url", "")),
            "sha256": str(raw.get("sha256", "")).lower(),
            "checksums": [],
        }
        if extra:
            out.update(extra)
        if not out["name"] or not out["url"]:
            return None
        return out

    cli_item = normalize_manifest_entry((mdata.get("cli") or {}).get(expected_abi))
    rt_item = normalize_manifest_entry((mdata.get("runtime") or {}).get(expected_abi))
    wv_plugin = (mdata.get("plugins") or {}).get("webview-cef") or {}
    wv_item = normalize_manifest_entry(
        wv_plugin.get(expected_abi),
        extra={"apiVersion": wv_plugin.get("apiVersion", 1)},
    )
    if req_exact and cli_item and cli_item["ver"] and tuple(cli_item["ver"]) != req_exact:
        sys.exit(
            f"Error: release manifest CLI version {cli_item['ver_str']} does not match "
            f"requested version {fmt_ver(req_exact)}."
        )
else:
    releases = json.loads(pathlib.Path(releases_path).read_text(encoding="utf-8"))
    if not isinstance(releases, list):
        sys.exit("Error: unexpected response from GitHub Releases API.")

    plat_re = r"linux-x86_64" if host_os == "linux" else r"(?:macos|darwin)-arm64"
    cli_asset_re = re.compile(
        rf"^artlet-(?!runtime-|webview-)v?(\d+\.\d+\.\d+)(?:-[A-Za-z0-9._]+)?-{plat_re}\.tar\.(?:gz|zst|xz)$"
    )
    rt_asset_re = re.compile(
        rf"^(?:artlet-runtime|runtime-pack)-(?:[A-Za-z0-9._]*?-)?v?(\d+\.\d+\.\d+)(?:-[A-Za-z0-9._]+)?-{plat_re}\.tar\.(?:gz|zst|xz)$"
    )
    rt_fallback_re = re.compile(
        rf"^(?:artlet-runtime|runtime-pack)-[^/]*-{plat_re}\.tar\.(?:gz|zst|xz)$"
    )
    wv_asset_re = re.compile(
        rf"^artlet-webview-cef-(?:[A-Za-z0-9._]*?-)?v?(\d+\.\d+\.\d+)(?:-[A-Za-z0-9._]+)?-{plat_re}\.tar\.(?:gz|zst|xz)$"
    )
    wv_fallback_re = re.compile(
        rf"^artlet-webview-cef-[^/]*-{plat_re}\.tar\.(?:gz|zst|xz)$"
    )

    def find_checksum_urls(assets, target_name):
        urls = []
        for a in assets:
            n = a.get("name", "")
            if n in (f"{target_name}.sha256", "SHA256SUMS.txt", "sha256sums.txt"):
                u = a.get("browser_download_url")
                if u:
                    urls.append(u)
        return urls

    def extract_api_sha256(asset):
        digest = asset.get("digest") or ""
        if isinstance(digest, str) and digest.startswith("sha256:") and len(digest) == 71:
            return digest[7:].lower()
        return ""

    cli_candidates = []
    rt_candidates = []
    wv_candidates = []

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
            sha = extract_api_sha256(asset)
            m_cli = cli_asset_re.match(name)
            if m_cli and not tag.startswith(("runtime-", "webview-")):
                ver = tuple(int(x) for x in m_cli.group(1).split("."))
                cli_candidates.append({
                    "ver": list(ver),
                    "ver_str": fmt_ver(ver),
                    "mm": (ver[0], ver[1]),
                    "tag": tag,
                    "name": name,
                    "url": url,
                    "sha256": sha,
                    "checksums": find_checksum_urls(assets, name),
                })
                continue
            m_rt = rt_asset_re.match(name)
            ver = tuple(int(x) for x in m_rt.group(1).split(".")) if m_rt else (tag_ver if rt_fallback_re.match(name) else None)
            if ver is not None:
                rt_candidates.append({
                    "ver": list(ver),
                    "ver_str": fmt_ver(ver),
                    "mm": (ver[0], ver[1]),
                    "tag": tag,
                    "name": name,
                    "url": url,
                    "sha256": sha,
                    "checksums": find_checksum_urls(assets, name),
                })
                continue
            m_wv = wv_asset_re.match(name)
            wver = tuple(int(x) for x in m_wv.group(1).split(".")) if m_wv else (tag_ver if wv_fallback_re.match(name) else None)
            if wver is not None:
                wv_candidates.append({
                    "ver": list(wver),
                    "ver_str": fmt_ver(wver),
                    "mm": (wver[0], wver[1]),
                    "tag": tag,
                    "name": name,
                    "url": url,
                    "sha256": sha,
                    "checksums": find_checksum_urls(assets, name),
                    "apiVersion": 1,
                })

    cli_candidates.sort(key=lambda c: tuple(c["ver"]), reverse=True)
    rt_candidates.sort(key=lambda c: tuple(c["ver"]), reverse=True)
    wv_candidates.sort(key=lambda c: tuple(c["ver"]), reverse=True)

    if want_cli:
        for c in cli_candidates:
            if req_exact and tuple(c["ver"]) != req_exact:
                continue
            if req_mm and c["mm"] != req_mm:
                continue
            cli_item = c
            target_mm = c["mm"]
            break
    elif target_mm is None:
        if installed_cli_ver:
            target_mm = (installed_cli_ver[0], installed_cli_ver[1])
        elif cli_candidates:
            target_mm = cli_candidates[0]["mm"]
        elif rt_candidates:
            target_mm = rt_candidates[0]["mm"]
        elif wv_candidates:
            target_mm = wv_candidates[0]["mm"]
        else:
            sys.exit("Error: no published releases found.")

    if target_mm is not None:
        for r in rt_candidates:
            if r["mm"] == target_mm:
                rt_item = r
                break
        for w in wv_candidates:
            if w["mm"] == target_mm:
                wv_item = w
                break
    if wv_item is None and wv_candidates:
        wv_item = wv_candidates[0]

if target_mm is None:
    sys.exit("Error: could not determine target Artlet series.")

selected_cli = None
skip_cli_reason = ""
if want_cli:
    if not cli_item:
        label = f" matching '{requested_ver}'" if requested_ver else ""
        sys.exit(f"Error: no published Artlet CLI release found for {expected_abi}{label}.")
    rec_cli_sha = str(((installed_state.get("cli") or {}).get("sha256")) or "").lower()
    target_cli_sha = str(cli_item.get("sha256") or "").lower()
    target_cli_ver = tuple(cli_item["ver"]) if cli_item.get("ver") else None
    cli_up_to_date = False
    if not force and (install_dir / "artlet").is_file():
        if target_cli_sha and rec_cli_sha:
            cli_up_to_date = (rec_cli_sha == target_cli_sha)
        elif installed_cli_ver and target_cli_ver and installed_cli_ver == target_cli_ver:
            cli_up_to_date = True
    if cli_up_to_date:
        skip_cli_reason = (
            f"Installed Artlet CLI {cli_item['ver_str']} is already up to date (pass --force to reinstall)."
        )
    else:
        selected_cli = cli_item

selected_rt = None
skip_rt_reason = ""
upgrade_rt_note = ""
if want_rt:
    if not rt_item:
        sys.exit(
            f"Error: no compatible Runtime Pack found for series {target_mm[0]}.{target_mm[1]}.x ({expected_abi})."
        )
    target_rt_ver = tuple(rt_item["ver"]) if rt_item.get("ver") else None
    if target_rt_ver and (target_rt_ver[0], target_rt_ver[1]) != target_mm:
        sys.exit(
            f"Error: Runtime Pack {rt_item['ver_str']} is not compatible with series "
            f"{target_mm[0]}.{target_mm[1]}.x."
        )
    rec_rt_sha = str(((installed_state.get("runtime") or {}).get("sha256")) or "").lower()
    target_rt_sha = str(rt_item.get("sha256") or "").lower()
    rt_up_to_date = False
    if (
        not force
        and installed_rt_ver is not None
        and installed_rt_abi == expected_abi
        and (installed_rt_ver[0], installed_rt_ver[1]) == target_mm
    ):
        if target_rt_sha and rec_rt_sha:
            rt_up_to_date = (rec_rt_sha == target_rt_sha)
        elif target_rt_ver and installed_rt_ver >= target_rt_ver:
            rt_up_to_date = True
    if rt_up_to_date:
        skip_rt_reason = (
            f"Installed Runtime Pack {fmt_ver(installed_rt_ver)} is already up to date "
            f"for series {target_mm[0]}.{target_mm[1]}.x (pass --force to reinstall)."
        )
    else:
        if installed_rt_ver is not None and installed_rt_abi == expected_abi:
            upgrade_rt_note = f"Upgrading Runtime Pack {fmt_ver(installed_rt_ver)} -> {rt_item['ver_str']}"
        selected_rt = rt_item

selected_wv = None
skip_wv_reason = ""
wv_hint = ""
rec_wv = (installed_state.get("plugins") or {}).get("webview-cef") or {}
rec_wv_sha = str(rec_wv.get("sha256") or "").lower()

if want_wv:
    if not wv_item:
        sys.exit(f"Error: no prebuilt webview-cef plugin found for {expected_abi}.")
    target_wv_sha = str(wv_item.get("sha256") or "").lower()
    wv_up_to_date = False
    if not force and installed_wv_present:
        if target_wv_sha and rec_wv_sha:
            wv_up_to_date = (rec_wv_sha == target_wv_sha)
        elif not target_wv_sha and rec_wv.get("version") == wv_item.get("ver_str"):
            wv_up_to_date = True
    if wv_up_to_date:
        skip_wv_reason = (
            f"Installed WebView plugin webview-cef {wv_item['ver_str']} is already up to date "
            f"(pass --force to reinstall)."
        )
    else:
        selected_wv = wv_item
elif wv_item:
    target_wv_sha = str(wv_item.get("sha256") or "").lower()
    if installed_wv_present and rec_wv_sha and target_wv_sha and rec_wv_sha != target_wv_sha:
        wv_hint = (
            f"Note: newer webview-cef ({wv_item['ver_str']}) is available; "
            f"rerun with --webview-only to update."
        )
    elif not installed_wv_present:
        wv_hint = "Tip: pass --with-webview (or --webview-only) to install the optional CEF WebView plugin."

plan = {
    "source": "manifest" if use_manifest else "github-api",
    "series": f"{target_mm[0]}.{target_mm[1]}",
    "hostAbi": expected_abi,
    "cli": selected_cli,
    "skip_cli_reason": skip_cli_reason,
    "runtime": selected_rt,
    "skip_runtime_reason": skip_rt_reason,
    "upgrade_runtime_note": upgrade_rt_note,
    "webview": selected_wv,
    "skip_webview_reason": skip_wv_reason,
    "webview_hint": wv_hint,
}
pathlib.Path(out_plan).write_text(json.dumps(plan, indent=2), encoding="utf-8")
PY

download_and_verify() {
    local kind="$1"
    local dest_archive="$2"
    local out_sha_file="$3"
    python3 - "$PLAN_JSON" "$kind" "$TMP_DIR" "$dest_archive" "$out_sha_file" <<'PY'
import hashlib
import json
import pathlib
import shutil
import subprocess
import sys
import urllib.parse

plan_path, kind, tmp_str, dest_str, out_sha_str = sys.argv[1:]
item = json.loads(pathlib.Path(plan_path).read_text(encoding="utf-8"))[kind]
tmp_dir = pathlib.Path(tmp_str)
dest = pathlib.Path(dest_str)

url = item["url"]
print(f"==> Downloading {item['name']} (from {item['tag']})...")
if url.startswith("file://"):
    parsed = urllib.parse.urlparse(url)
    src_path = pathlib.Path(urllib.parse.unquote(parsed.path))
    shutil.copyfile(src_path, dest)
else:
    subprocess.run(["curl", "-fL", "--retry", "3", url, "-o", str(dest)], check=True)

expected_sha = (item.get("sha256") or "").lower()
if not expected_sha:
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

h = hashlib.sha256()
with dest.open("rb") as f:
    for chunk in iter(lambda: f.read(1024 * 1024), b""):
        h.update(chunk)
actual_sha = h.hexdigest().lower()

if expected_sha:
    if actual_sha != expected_sha:
        sys.exit(f"Error: SHA-256 mismatch for {item['name']} (expected {expected_sha}, got {actual_sha}).")
    print(f"    Verified SHA-256: {actual_sha}")
else:
    print(f"    SHA-256: {actual_sha}")

pathlib.Path(out_sha_str).write_text(actual_sha, encoding="utf-8")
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

record_installed_component() {
    local kind="$1"
    local sha_file="$2"
    python3 - "$INSTALL_DIR" "$PLAN_JSON" "$kind" "$sha_file" <<'PY'
import json
import os
import pathlib
import sys

install_dir = pathlib.Path(sys.argv[1])
plan = json.loads(pathlib.Path(sys.argv[2]).read_text(encoding="utf-8"))
kind = sys.argv[3]
sha = pathlib.Path(sys.argv[4]).read_text(encoding="utf-8").strip().lower()
item = plan[kind]

state_path = install_dir / ".artlet-installed.json"
state = {}
if state_path.is_file():
    try:
        loaded = json.loads(state_path.read_text(encoding="utf-8"))
        if isinstance(loaded, dict):
            state = loaded
    except (OSError, ValueError):
        pass

state["schemaVersion"] = 1
entry = {
    "version": item.get("ver_str", ""),
    "tag": item.get("tag", ""),
    "name": item.get("name", ""),
    "sha256": sha,
    "hostAbi": plan.get("hostAbi", ""),
}
if kind == "webview":
    entry["apiVersion"] = item.get("apiVersion", 1)
    plugins = state.get("plugins")
    if not isinstance(plugins, dict):
        plugins = {}
    plugins["webview-cef"] = entry
    state["plugins"] = plugins
else:
    state[kind] = entry

tmp_state = install_dir / f".artlet-installed.json.tmp.{os.getpid()}"
tmp_state.write_text(json.dumps(state, indent=2) + "\n", encoding="utf-8")
os.replace(tmp_state, state_path)
PY
}

mkdir -p "$INSTALL_DIR"

plan_field() {
    python3 - "$PLAN_JSON" "$1" <<'PY'
import json, sys
data = json.load(open(sys.argv[1], encoding="utf-8"))
cur = data
for key in sys.argv[2].split("."):
    if isinstance(cur, dict) and key in cur:
        cur = cur[key]
    else:
        cur = None
        break
if cur is None:
    print("")
elif isinstance(cur, bool):
    print("1" if cur else "0")
elif isinstance(cur, (dict, list)):
    print("1" if cur else "0")
else:
    print(cur)
PY
}

HAS_CLI="$(plan_field cli)"
SKIP_CLI_MSG="$(plan_field skip_cli_reason)"
HAS_RT="$(plan_field runtime)"
SKIP_RT_MSG="$(plan_field skip_runtime_reason)"
UPGRADE_RT_NOTE="$(plan_field upgrade_runtime_note)"
HAS_WV="$(plan_field webview)"
SKIP_WV_MSG="$(plan_field skip_webview_reason)"
WV_HINT="$(plan_field webview_hint)"

CHANGED_CLI_OR_RT=0
CHANGED_ANY=0

if [[ -n "$SKIP_CLI_MSG" ]]; then
    echo "==> $SKIP_CLI_MSG"
elif [[ "$HAS_CLI" == "1" ]]; then
    CLI_NAME="$(plan_field cli.name)"
    CLI_ARCHIVE="$TMP_DIR/$CLI_NAME"
    CLI_SHA="$TMP_DIR/cli.sha256"
    download_and_verify cli "$CLI_ARCHIVE" "$CLI_SHA"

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
    # Copy CLI files into INSTALL_DIR while preserving runtime/, plugins/, and state metadata.
    cp -RPp "$CLI_SRC"/. "$INSTALL_DIR"/
    chmod +x "$INSTALL_DIR/artlet"
    record_installed_component cli "$CLI_SHA"
    CHANGED_CLI_OR_RT=1
    CHANGED_ANY=1
fi

if [[ -n "$SKIP_RT_MSG" ]]; then
    echo "==> $SKIP_RT_MSG"
elif [[ "$HAS_RT" == "1" ]]; then
    if [[ -n "$UPGRADE_RT_NOTE" ]]; then
        echo "==> $UPGRADE_RT_NOTE"
    fi
    RT_NAME="$(plan_field runtime.name)"
    RT_ARCHIVE="$TMP_DIR/$RT_NAME"
    RT_SHA="$TMP_DIR/runtime.sha256"
    download_and_verify runtime "$RT_ARCHIVE" "$RT_SHA"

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
    record_installed_component runtime "$RT_SHA"
    CHANGED_CLI_OR_RT=1
    CHANGED_ANY=1
fi

if [[ -n "$SKIP_WV_MSG" ]]; then
    echo "==> $SKIP_WV_MSG"
elif [[ "$HAS_WV" == "1" ]]; then
    WV_NAME="$(plan_field webview.name)"
    WV_ARCHIVE="$TMP_DIR/$WV_NAME"
    WV_SHA="$TMP_DIR/webview.sha256"
    download_and_verify webview "$WV_ARCHIVE" "$WV_SHA"

    WV_STAGE="$TMP_DIR/wv-extract"
    extract_tarball "$WV_ARCHIVE" "$WV_STAGE"
    WV_SRC="$(python3 - "$WV_STAGE" <<'PY'
import json, pathlib, sys
stage = pathlib.Path(sys.argv[1])
candidates = []
for m in stage.rglob("manifest.json"):
    if not m.is_file() or not (m.parent / "engine.jar").is_file():
        continue
    try:
        data = json.loads(m.read_text(encoding="utf-8"))
        if isinstance(data, dict) and data.get("factoryClass"):
            candidates.append(m.parent)
    except (OSError, ValueError):
        continue
if not candidates:
    sys.exit("Error: valid webview-cef plugin (manifest.json + engine.jar) not found in archive.")
candidates.sort(key=lambda p: len(p.parts))
print(candidates[0])
PY
)"
    mkdir -p "$INSTALL_DIR/plugins"
    WV_STAGED_DEST="$INSTALL_DIR/plugins/.webview-cef.new.$$"
    rm -rf "$WV_STAGED_DEST"
    mv "$WV_SRC" "$WV_STAGED_DEST"
    rm -rf "$INSTALL_DIR/plugins/webview-cef"
    mv "$WV_STAGED_DEST" "$INSTALL_DIR/plugins/webview-cef"
    record_installed_component webview "$WV_SHA"
    CHANGED_ANY=1
fi

if [[ "$OS_NAME" == "Darwin" && "$CHANGED_ANY" -eq 1 ]]; then
    xattr -dr com.apple.quarantine "$INSTALL_DIR" 2>/dev/null || true
    if [[ "$CHANGED_CLI_OR_RT" -eq 1 && -x "$INSTALL_DIR/artlet" ]]; then
        if [[ -f "$INSTALL_DIR/runtime/manifest.json" ]]; then
            "$INSTALL_DIR/artlet" prepare --runtime-pack "$INSTALL_DIR/runtime"
        else
            "$INSTALL_DIR/artlet" prepare
        fi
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

if [[ -n "$WV_HINT" ]]; then
    echo "    $WV_HINT"
fi
