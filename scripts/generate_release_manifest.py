#!/usr/bin/env python3
"""Generate and validate release-manifest.json for Artlet GitHub Releases.

Combines freshly built CLI release archives in --dist-dir with the pinned
compatible Runtime Pack and plugin entries from scripts/release_components.json.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import re
import sys

REQUIRED_ABIS = ("darwin-arm64", "linux-x86_64")
SEMVER_RE = re.compile(r"^v?(\d+)\.(\d+)\.(\d+)$")
SHA256_RE = re.compile(r"^[0-9a-f]{64}$")

PLATFORM_BY_SUFFIX = (
    ("linux-x86_64", "linux-x86_64"),
    ("macos-arm64", "darwin-arm64"),
    ("darwin-arm64", "darwin-arm64"),
)


def fail(msg: str) -> None:
    print(f"Error: {msg}", file=sys.stderr)
    sys.exit(1)


def parse_semver(text: str) -> tuple[int, int, int] | None:
    m = SEMVER_RE.match(text.strip())
    if not m:
        return None
    return (int(m.group(1)), int(m.group(2)), int(m.group(3)))


def read_cmake_version(path: pathlib.Path) -> tuple[int, int, int]:
    text = path.read_text(encoding="utf-8")
    m = re.search(r"project\s*\(\s*artlet\s+VERSION\s+(\d+)\.(\d+)\.(\d+)\b", text)
    if not m:
        fail(f"Could not parse project(artlet VERSION ...) from {path}")
    return (int(m.group(1)), int(m.group(2)), int(m.group(3)))


def read_runtime_api_version(path: pathlib.Path) -> int:
    text = path.read_text(encoding="utf-8")
    m = re.search(r"#define\s+ARTLET_RUNTIME_API_VERSION\s+(\d+)u?\b", text)
    if not m:
        fail(f"Could not parse ARTLET_RUNTIME_API_VERSION from {path}")
    return int(m.group(1))


def read_webview_plugin_api_version(path: pathlib.Path) -> int | None:
    if not path.is_file():
        return None
    data = json.loads(path.read_text(encoding="utf-8"))
    val = data.get("apiVersion")
    return val if isinstance(val, int) else None


def sha256_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest().lower()


def release_asset_url(repo: str, tag: str, name: str) -> str:
    return f"https://github.com/{repo}/releases/download/{tag}/{name}"


def validate_asset_entry(entry: object, label: str, expected_series: str | None = None) -> dict:
    if not isinstance(entry, dict):
        fail(f"{label} must be a JSON object")
    version = entry.get("version")
    tag = entry.get("tag")
    name = entry.get("name")
    sha256 = entry.get("sha256")
    size = entry.get("size")
    url = entry.get("url")

    if not isinstance(version, str) or not parse_semver(version):
        fail(f"{label}.version must be x.y.z (got {version!r})")
    if expected_series is not None:
        v = parse_semver(version)
        assert v is not None
        actual_series = f"{v[0]}.{v[1]}"
        if actual_series != expected_series:
            fail(
                f"{label}.version '{version}' series ({actual_series}) "
                f"does not match runtimeSeries '{expected_series}'"
            )
    if not isinstance(tag, str) or not tag.strip():
        fail(f"{label}.tag must be a non-empty string")
    if not isinstance(name, str) or not name.strip() or "/" in name:
        fail(f"{label}.name must be a valid filename (got {name!r})")
    if not isinstance(sha256, str) or not SHA256_RE.match(sha256):
        fail(f"{label}.sha256 must be a 64-char lowercase hex digest")
    if size is not None and (not isinstance(size, int) or isinstance(size, bool) or size <= 0):
        fail(f"{label}.size must be a positive integer")
    if url is not None and (not isinstance(url, str) or not url.startswith(("https://", "http://", "file://"))):
        fail(f"{label}.url must be a valid URL")

    out = {
        "version": version.lstrip("v"),
        "tag": tag,
        "name": name,
        "sha256": sha256,
    }
    if size is not None:
        out["size"] = size
    if url is not None:
        out["url"] = url
    return out


def load_and_validate_components(
    components_path: pathlib.Path,
    cmake_path: pathlib.Path,
    runtime_api_path: pathlib.Path,
    webview_manifest_path: pathlib.Path,
) -> tuple[dict, tuple[int, int, int], int]:
    cmake_ver = read_cmake_version(cmake_path)
    cmake_series = f"{cmake_ver[0]}.{cmake_ver[1]}"
    runtime_api = read_runtime_api_version(runtime_api_path)

    try:
        raw = json.loads(components_path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        fail(f"Failed to read {components_path}: {exc}")

    if not isinstance(raw, dict):
        fail(f"{components_path} root must be a JSON object")
    if raw.get("schemaVersion") != 1:
        fail(f"{components_path}: schemaVersion must be 1")
    if raw.get("runtimeSeries") != cmake_series:
        fail(
            f"{components_path}: runtimeSeries ({raw.get('runtimeSeries')!r}) "
            f"does not match CMakeLists.txt MAJOR.MINOR ({cmake_series!r})"
        )
    if raw.get("runtimeApiVersion") != runtime_api:
        fail(
            f"{components_path}: runtimeApiVersion ({raw.get('runtimeApiVersion')!r}) "
            f"does not match ARTLET_RUNTIME_API_VERSION ({runtime_api!r})"
        )

    runtime_raw = raw.get("runtime")
    if not isinstance(runtime_raw, dict):
        fail(f"{components_path}: missing 'runtime' object")
    runtime_clean: dict[str, dict] = {}
    for abi in REQUIRED_ABIS:
        if abi not in runtime_raw:
            fail(f"{components_path}: runtime missing required ABI '{abi}'")
        runtime_clean[abi] = validate_asset_entry(
            runtime_raw[abi], f"runtime.{abi}", expected_series=cmake_series
        )

    plugins_raw = raw.get("plugins")
    if not isinstance(plugins_raw, dict):
        fail(f"{components_path}: missing 'plugins' object")
    plugins_clean: dict[str, dict] = {}
    expected_cef_api = read_webview_plugin_api_version(webview_manifest_path)

    for plugin_id, pdata in plugins_raw.items():
        if not isinstance(pdata, dict):
            fail(f"{components_path}: plugins.{plugin_id} must be an object")
        api_ver = pdata.get("apiVersion")
        if not isinstance(api_ver, int) or isinstance(api_ver, bool) or api_ver < 1:
            fail(f"{components_path}: plugins.{plugin_id}.apiVersion must be a positive integer")
        if plugin_id == "webview-cef" and expected_cef_api is not None and api_ver != expected_cef_api:
            fail(
                f"{components_path}: plugins.webview-cef.apiVersion ({api_ver}) "
                f"does not match {webview_manifest_path} ({expected_cef_api})"
            )
        pclean: dict[str, object] = {"apiVersion": api_ver}
        for abi in REQUIRED_ABIS:
            if abi in pdata:
                pclean[abi] = validate_asset_entry(pdata[abi], f"plugins.{plugin_id}.{abi}")
        plugins_clean[plugin_id] = pclean

    if "webview-cef" not in plugins_clean:
        fail(f"{components_path}: plugins must define 'webview-cef'")
    for abi in REQUIRED_ABIS:
        if abi not in plugins_clean["webview-cef"]:
            fail(f"{components_path}: plugins.webview-cef missing required ABI '{abi}'")

    return (
        {
            "schemaVersion": 1,
            "runtimeSeries": cmake_series,
            "runtimeApiVersion": runtime_api,
            "runtime": runtime_clean,
            "plugins": plugins_clean,
        },
        cmake_ver,
        runtime_api,
    )


def detect_abi(filename: str) -> str | None:
    stem = re.sub(r"\.tar\.(?:gz|zst|xz)$", "", filename)
    for suffix, abi in PLATFORM_BY_SUFFIX:
        if stem.endswith(f"-{suffix}"):
            return abi
    return None


def parse_sha256sums(path: pathlib.Path) -> dict[str, str]:
    sums: dict[str, str] = {}
    if not path.is_file():
        return sums
    for line in path.read_text(encoding="utf-8", errors="ignore").splitlines():
        parts = line.strip().split()
        if len(parts) >= 2 and SHA256_RE.match(parts[0].lower()):
            sums[parts[-1].lstrip("*")] = parts[0].lower()
    return sums


def materialize_urls(entries: dict[str, dict], repo: str) -> dict[str, dict]:
    out: dict[str, dict] = {}
    for abi, entry in entries.items():
        copied = dict(entry)
        copied["url"] = copied.get("url") or release_asset_url(repo, copied["tag"], copied["name"])
        out[abi] = copied
    return out


def main() -> None:
    repo_root = pathlib.Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser(description="Generate or validate Artlet release-manifest.json.")
    parser.add_argument(
        "--components",
        type=pathlib.Path,
        default=repo_root / "scripts" / "release_components.json",
        help="Path to pinned components JSON.",
    )
    parser.add_argument(
        "--cmake",
        type=pathlib.Path,
        default=repo_root / "CMakeLists.txt",
        help="Path to CMakeLists.txt.",
    )
    parser.add_argument(
        "--runtime-api",
        type=pathlib.Path,
        default=repo_root / "include" / "artlet" / "runtime_api.h",
        help="Path to include/artlet/runtime_api.h.",
    )
    parser.add_argument(
        "--webview-manifest",
        type=pathlib.Path,
        default=repo_root / "plugins" / "webview-cef" / "manifest.json",
        help="Path to plugins/webview-cef/manifest.json.",
    )
    parser.add_argument(
        "--validate-only",
        action="store_true",
        help="Validate pinned components and repo version metadata without building a manifest.",
    )
    parser.add_argument("--repo", default="yearsyan/artlet", help="GitHub owner/repo.")
    parser.add_argument("--tag", help="Release tag (e.g. v0.1.12 or dev-<sha>).")
    parser.add_argument("--dist-dir", type=pathlib.Path, help="Directory containing built release tarballs.")
    parser.add_argument("--output", type=pathlib.Path, help="Output path for release-manifest.json.")
    parser.add_argument(
        "--allow-partial-cli",
        action="store_true",
        help="Allow fewer than all required ABIs in --dist-dir (for local single-platform tests).",
    )
    args = parser.parse_args()

    components, cmake_ver, runtime_api = load_and_validate_components(
        args.components, args.cmake, args.runtime_api, args.webview_manifest
    )
    cmake_ver_str = f"{cmake_ver[0]}.{cmake_ver[1]}.{cmake_ver[2]}"
    series_str = f"{cmake_ver[0]}.{cmake_ver[1]}"

    if args.validate_only:
        print(
            f"OK: release components valid (cmake={cmake_ver_str}, "
            f"series={series_str}, runtimeApiVersion={runtime_api})"
        )
        return

    if not args.tag or not args.dist_dir or not args.output:
        fail("--tag, --dist-dir, and --output are required unless --validate-only is set")
    if not args.dist_dir.is_dir():
        fail(f"--dist-dir does not exist: {args.dist_dir}")

    tag_ver = parse_semver(args.tag)
    if tag_ver is not None:
        if tag_ver != cmake_ver:
            fail(
                f"Release tag '{args.tag}' does not match CMakeLists.txt version '{cmake_ver_str}'"
            )
        release_version = f"{tag_ver[0]}.{tag_ver[1]}.{tag_ver[2]}"
    else:
        release_version = cmake_ver_str

    sha_sums = parse_sha256sums(args.dist_dir / "SHA256SUMS.txt")

    cli_entries: dict[str, dict] = {}
    runtime_entries = materialize_urls(components["runtime"], args.repo)
    plugins_out: dict[str, dict] = {}
    for plugin_id, pdata in components["plugins"].items():
        pclean: dict[str, object] = {"apiVersion": pdata["apiVersion"]}
        for abi, entry in pdata.items():
            if abi == "apiVersion":
                continue
            assert isinstance(entry, dict)
            copied = dict(entry)
            copied["url"] = copied.get("url") or release_asset_url(args.repo, copied["tag"], copied["name"])
            pclean[abi] = copied
        plugins_out[plugin_id] = pclean

    archives = sorted(
        p for p in args.dist_dir.iterdir()
        if p.is_file() and re.search(r"\.tar\.(?:gz|zst|xz)$", p.name)
    )

    for archive in archives:
        name = archive.name
        abi = detect_abi(name)
        if not abi:
            continue
        digest = sha256_file(archive)
        if name in sha_sums and sha_sums[name] != digest:
            fail(f"SHA256SUMS.txt mismatch for {name}: file={digest}, sums={sha_sums[name]}")
        entry = {
            "version": release_version,
            "tag": args.tag,
            "name": name,
            "url": release_asset_url(args.repo, args.tag, name),
            "sha256": digest,
            "size": archive.stat().st_size,
        }
        if name.startswith("artlet-runtime-") or name.startswith("runtime-pack-"):
            runtime_entries[abi] = entry
        elif name.startswith("artlet-webview-cef-"):
            plugins_out["webview-cef"][abi] = entry
        elif name.startswith("artlet-"):
            cli_entries[abi] = entry

    if not args.allow_partial_cli:
        missing = [abi for abi in REQUIRED_ABIS if abi not in cli_entries]
        if missing:
            fail(f"Missing CLI archives in {args.dist_dir} for ABIs: {', '.join(missing)}")
    elif not cli_entries:
        fail(f"No CLI archives found in {args.dist_dir}")

    manifest = {
        "schemaVersion": 1,
        "repo": args.repo,
        "tag": args.tag,
        "version": release_version,
        "series": series_str,
        "runtimeApiVersion": runtime_api,
        "cli": cli_entries,
        "runtime": runtime_entries,
        "plugins": plugins_out,
    }

    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print(f"Generated {args.output} (tag={args.tag}, version={release_version})")


if __name__ == "__main__":
    main()
