#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
CONF_FILE=""
BOOT_IMAGE=auto
for arg in "$@"; do
    case "$arg" in
        --boot-image) BOOT_IMAGE=yes ;;
        --no-boot-image) BOOT_IMAGE=no ;;
        -h|--help) echo "Usage: $0 [CONFIG] [--boot-image|--no-boot-image] (default on for API 37 Linux x86_64)"; exit 0 ;;
        -*) echo "Unknown option: $arg" >&2; exit 2 ;;
        *) [[ -z "$CONF_FILE" ]] || { echo "Only one configuration file is accepted" >&2; exit 2; }
           CONF_FILE="$arg" ;;
    esac
done
CONF_FILE="${CONF_FILE:-$ROOT_DIR/manifests/android-17.0.0_r2.conf}"

REQUIRED_PATCHES=()
# shellcheck source=/dev/null
source "$CONF_FILE"

AOSP_WORK_DIR="${AOSP_WORK_DIR:-$HOME/work/artlet-aosp}"
PACK_OUT_DIR="${PACK_OUT_DIR:-$HOME/work/runtime-packs/api${ANDROID_API_LEVEL}-${HOST_ABI}}"
HOST_OUT="$AOSP_WORK_DIR/out/host/linux-x86"

die() {
    echo "Error: $*" >&2
    exit 1
}

require_file() {
    [[ -f "$1" && -s "$1" && -r "$1" ]] || die "Missing, empty or unreadable file: $1"
}

[[ -d "$HOST_OUT/lib64" ]] || die "Missing $HOST_OUT/lib64. Run build-host-runtime.sh first."
if (( ANDROID_API_LEVEL >= 37 )); then
    JNI_TARGET=libandroid_runtime_artlet
    command -v readelf >/dev/null || die "Install binutils (readelf) to verify native dependencies."
    # File targets in the locked build configuration are mandatory. Module names
    # such as framework-minus-apex do not identify an installed path.
    for target in "${HOST_BUILD_TARGETS[@]}"; do
        if [[ "$target" == out/* ]]; then
            require_file "$AOSP_WORK_DIR/$target"
        fi
    done
    FW_DIR="$AOSP_WORK_DIR/${FRAMEWORK_OUT:?Missing FRAMEWORK_OUT in pack config}"
    require_file "$FW_DIR/framework.jar"
    (( ${#REQUIRED_PATCHES[@]} )) || die "Missing REQUIRED_PATCHES in $CONF_FILE"
    for patch in "${REQUIRED_PATCHES[@]}"; do
        require_file "$ROOT_DIR/patches/$patch"
    done
else
    # The Android 16 fallback predates the dedicated targets and product path.
    JNI_TARGET=libandroid_runtime
    if [[ -f "$HOST_OUT/lib64/libandroid_runtime_artlet.so" ]]; then
        JNI_TARGET=libandroid_runtime_artlet
    fi
    require_file "$HOST_OUT/lib64/libart.so"
    require_file "$HOST_OUT/lib64/$JNI_TARGET.so"
    fw_dirs=("$AOSP_WORK_DIR"/out/target/product/*/system/framework)
    FW_DIR="${fw_dirs[0]}"
fi

# Only clean up our private staging directory. The live pack stays in place
# until the validated directory and its manifest can be published together.
DEST_DIR="$PACK_OUT_DIR"
parent="$(dirname -- "$DEST_DIR")"
case "$(basename -- "$DEST_DIR")" in
    /|.|..) die "Unsafe PACK_OUT_DIR: $DEST_DIR" ;;
esac
mkdir -p -- "$parent"
STAGING_DIR="$(mktemp -d -- "$parent/.artlet-pack.XXXXXXXX")"
trap 'rm -rf -- "$STAGING_DIR"' EXIT
PACK_OUT_DIR="$STAGING_DIR/pack"
mkdir -p -- "$PACK_OUT_DIR"/{bin,lib64,bootclasspath,framework,com.android.i18n,com.android.tzdata,fonts,etc/security/cacerts}

# Copy host ART binaries.
for bin_name in dalvikvm dalvikvm64 dex2oat dex2oat64; do
    if [[ -e "$HOST_OUT/bin/$bin_name" ]]; then
        cp -a -- "$HOST_OUT/bin/$bin_name" "$PACK_OUT_DIR/bin/"
    fi
done

# Omit stale Layoutlib outputs. Dereference build-tree library symlinks so
# they cannot make a missing dependency appear to be present in the pack.
libraries=()
for lib in "$HOST_OUT/lib64/"*.so*; do
    if [[ "$JNI_TARGET" == libandroid_runtime_artlet ]]; then
        case "${lib##*/}" in
            libandroid_runtime.so|libravenwood_runtime.so|libhwui.so) continue ;;
        esac
    fi
    libraries+=("$lib")
done
cp -aL -- "${libraries[@]}" "$PACK_OUT_DIR/lib64/"

# Copy ICU / tzdata APEX layouts expected by ANDROID_I18N_ROOT and ANDROID_TZDATA_ROOT.
for apex in com.android.i18n com.android.tzdata; do
    if [[ -d "$HOST_OUT/$apex" ]]; then
        cp -aL -- "$HOST_OUT/$apex/." "$PACK_OUT_DIR/$apex/"
    fi
done

# Copy hostdex bootclasspath jars in exact ART bootstrap order (core-oj MUST come first).
ORDERED_JARS=(
    "core-oj-hostdex.jar"
    "core-libart-hostdex.jar"
    "core-icu4j-hostdex.jar"
    "bouncycastle-hostdex.jar"
    "conscrypt-hostdex.jar"
    "okhttp-hostdex.jar"
    "apache-xml-hostdex.jar"
)

BCP_ITEMS=()
copy_boot_jar() {
    if (( ANDROID_API_LEVEL >= 37 )); then
        require_file "$1"
    fi
    if [[ -f "$1" ]]; then
        cp -aL -- "$1" "$PACK_OUT_DIR/bootclasspath/"
        BCP_ITEMS+=("bootclasspath/${1##*/}")
    fi
}
for jar in "${ORDERED_JARS[@]}"; do
    copy_boot_jar "$HOST_OUT/framework/$jar"
done

# Always take framework.jar, ext.jar, and framework-res.apk from the same product.
copy_boot_jar "$FW_DIR/framework.jar"
copy_boot_jar "$FW_DIR/ext.jar"
MODULES="$AOSP_WORK_DIR/out/soong/.intermediates/packages/modules"
copy_boot_jar "$MODULES/ConfigInfrastructure/framework/framework-configinfrastructure.impl/android_common/aligned/framework-configinfrastructure.jar"
copy_boot_jar "$MODULES/StatsD/framework/framework-statsd.impl/android_common/aligned/framework-statsd.jar"
copy_boot_jar "$AOSP_WORK_DIR/out/soong/.intermediates/external/conscrypt/framework-conscrypt-nsc.impl/android_common/aligned/framework-conscrypt-nsc.jar"
copy_boot_jar "$MODULES/Connectivity/framework/framework-connectivity.impl/android_common/aligned/framework-connectivity.jar"
copy_boot_jar "$MODULES/Connectivity/framework-t/framework-connectivity-t.impl/android_common/aligned/framework-connectivity-t.jar"
copy_boot_jar "$MODULES/Profiling/framework/framework-profiling.impl/android_common/aligned/framework-profiling.jar"
copy_boot_jar "$MODULES/SdkExtensions/java/android/os/ext/framework-sdkextensions.impl/android_common/aligned/framework-sdkextensions.jar"

if (( ANDROID_API_LEVEL >= 37 )); then
    SOONG_INTERMEDIATES="$AOSP_WORK_DIR/out/soong/.intermediates"
    copy_boot_jar "$SOONG_INTERMEDIATES/packages/providers/MediaProvider/apex/framework/framework-mediaprovider.impl/android_common/aligned/framework-mediaprovider.jar"
    copy_boot_jar "$SOONG_INTERMEDIATES/frameworks/base/libs/hwui/framework-graphics.impl/android_common/aligned/framework-graphics.jar"
    copy_boot_jar "$MODULES/Connectivity/Tethering/common/TetheringLib/framework-tethering.impl/android_common/aligned/framework-tethering.jar"
    copy_boot_jar "$SOONG_INTERMEDIATES/frameworks/base/location/framework-location.impl/android_common/aligned/framework-location.jar"
    copy_boot_jar "$MODULES/Bluetooth/framework/framework-bluetooth.impl/android_common/aligned/framework-bluetooth.jar"
    copy_boot_jar "$MODULES/Wifi/framework/framework-wifi.impl/android_common/aligned/framework-wifi.jar"
    copy_boot_jar "$MODULES/Nfc/framework/framework-nfc.impl/android_common/aligned/framework-nfc.jar"
    copy_boot_jar "$MODULES/Telephony/telecom/framework/framework-telecom.impl/android_common/aligned/framework-telecom.jar"
    copy_boot_jar "$SOONG_INTERMEDIATES/external/apache-http/org.apache.http.legacy.impl/android_common/aligned/org.apache.http.legacy.jar"
fi

FW_RES="$FW_DIR/framework-res.apk"
if [[ -f "$FW_RES" ]]; then
    cp -aL -- "$FW_RES" "$PACK_OUT_DIR/framework/framework-res.apk"
fi

# Copy official AOSP CA root certificates (<hash>.0) expected by Conscrypt TrustedCertificateStore
# and Android NetworkSecurityConfig SystemCertificateSource under $ANDROID_ROOT/etc/security/cacerts.
CA_CERTS_SRC=""
for cand in \
    "$AOSP_WORK_DIR/system/ca-certificates/files" \
    "$AOSP_WORK_DIR/external/conscrypt/apex/ca-certificates/files"; do
    if [[ -d "$cand" ]]; then
        CA_CERTS_SRC="$cand"
        break
    fi
done
if [[ -n "$CA_CERTS_SRC" ]]; then
    cp -aL -- "$CA_CERTS_SRC"/. "$PACK_OUT_DIR/etc/security/cacerts/"
elif (( ANDROID_API_LEVEL >= 37 )); then
    die "Missing AOSP CA certificates directory under system/ca-certificates/files"
fi

# Copy minimal host font set (Roboto + monospace + CJK fallback) when present in AOSP tree.
FONT_SOURCES=(
    "$AOSP_WORK_DIR/external/roboto-fonts/RobotoStatic-Regular.ttf:Roboto-Regular.ttf"
    "$AOSP_WORK_DIR/external/roboto-flex-fonts/RobotoFlex-Regular.ttf:RobotoFlex-Regular.ttf"
    "$AOSP_WORK_DIR/frameworks/base/data/fonts/DroidSansMono.ttf:DroidSansMono.ttf"
    "$AOSP_WORK_DIR/frameworks/base/data/fonts/DroidSansFallback.ttf:DroidSansFallback.ttf"
)
for spec in "${FONT_SOURCES[@]}"; do
    src="${spec%%:*}"
    dst_name="${spec##*:}"
    if [[ -f "$src" ]]; then
        cp -aL -- "$src" "$PACK_OUT_DIR/fonts/$dst_name"
    fi
done

# Generate minimal Android 17 font_fallback.xml and legacy fonts.xml inside fonts/.
if [[ -f "$PACK_OUT_DIR/fonts/Roboto-Regular.ttf" ]]; then
    cat > "$PACK_OUT_DIR/fonts/font_fallback.xml" <<'XML'
<?xml version="1.0" encoding="utf-8"?>
<familyset version="23">
    <family name="sans-serif">
        <font weight="400" style="normal">Roboto-Regular.ttf</font>
    </family>
    <family name="monospace">
        <font weight="400" style="normal">DroidSansMono.ttf</font>
    </family>
    <family name="serif">
        <font weight="400" style="normal">Roboto-Regular.ttf</font>
    </family>
    <family lang="zh-Hans">
        <font weight="400" style="normal">DroidSansFallback.ttf</font>
    </family>
    <alias name="arial" to="sans-serif" />
    <alias name="helvetica" to="sans-serif" />
    <alias name="roboto" to="sans-serif" />
    <alias name="sans-serif-medium" to="sans-serif" weight="500" />
</familyset>
XML
    cp -a -- "$PACK_OUT_DIR/fonts/font_fallback.xml" "$PACK_OUT_DIR/fonts/fonts.xml"
fi

python3 -B - "$PACK_OUT_DIR" "$DEST_DIR" "$AOSP_WORK_DIR" "$ROOT_DIR/patches" \
    "$ANDROID_API_LEVEL" "$AOSP_TAG" "$HOST_ABI" "$JNI_TARGET" "$BOOT_IMAGE" \
    "${BCP_ITEMS[@]}" -- "${REQUIRED_PATCHES[@]}" <<'PY'
import ctypes
import hashlib
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import xml.etree.ElementTree as ET
import zipfile

pack_dir, dest_dir, aosp_dir, patches_dir = map(pathlib.Path, sys.argv[1:5])
api_level, aosp_tag, host_abi, jni_target, image_mode = sys.argv[5:10]
strict = int(api_level) >= 37
libandroid_rt_rel = f"lib64/{jni_target}.so"
sep = sys.argv.index("--", 10)
bcp_items = sys.argv[10:sep]
required_patches = set(sys.argv[sep + 1:])
has_framework = "bootclasspath/framework.jar" in bcp_items

def require_artifact(rel):
    path = pack_dir / rel
    if not path.is_file() or not path.stat().st_size:
        sys.exit(f"Error: Missing or empty pack file: {rel}")
    if pack_dir.resolve() not in path.resolve().parents:
        sys.exit(f"Error: Pack file points outside the pack: {rel}")
    return path

def check_archive(rel, *entries):
    path = require_artifact(rel)
    try:
        with zipfile.ZipFile(path) as archive:
            for entry in entries:
                if entry not in archive.namelist() or not archive.getinfo(entry).file_size:
                    sys.exit(f"Error: Missing or empty {entry} in {rel}")
            corrupt = archive.testzip()
            if corrupt:
                sys.exit(f"Error: Failed CRC check for {corrupt} in {rel}")
    except zipfile.BadZipFile as e:
        sys.exit(f"Error: Invalid archive {rel}: {e}")

def check_native_dependencies():
    # Check DT_NEEDED without executing any target binaries or consulting LD_LIBRARY_PATH.
    # Only the Linux loader and glibc are provided by the host.
    system = {"ld-linux-x86-64.so.2", "libc.so.6", "libdl.so.2", "libm.so.6",
              "libpthread.so.0", "librt.so.1"}
    required_links = {
        "lib64/libart.so": {"libnativeloader.so", "libnativebridge.so"},
        libandroid_rt_rel: {"libhwui_artlet.so", "libbase.so", "libnativehelper.so"},
        "lib64/libandroid_artlet.so": {f"{jni_target}.so"},
        "lib64/libhwui_artlet.so": {"libbase.so", "libnativehelper.so"},
    }
    # ART and the JDK also dlopen several libraries by name.
    pending = {"bin/dalvikvm", "lib64/libart.so", "lib64/libjavacore.so",
               "lib64/libjavacrypto.so", "lib64/libopenjdk.so", "lib64/libopenjdkjvm.so",
               "lib64/libicu_jni.so", *required_links}
    seen = set()
    while pending:
        rel = pending.pop()
        path = require_artifact(rel)
        seen.add(rel)
        result = subprocess.run(["readelf", "-Wd", "--", str(path)], capture_output=True,
                                text=True, env={**os.environ, "LC_ALL": "C"})
        needed = set(re.findall(r"\(NEEDED\).*?\[([^]]+)\]", result.stdout))
        if result.returncode or "Dynamic section" not in result.stdout:
            sys.exit(f"Error: Invalid dynamic ELF {rel}: {result.stderr.strip()}")
        soname = re.search(r"\(SONAME\).*?\[([^]]+)\]", result.stdout)
        if rel in required_links and (not soname or soname[1] != path.name):
            sys.exit(f"Error: Wrong Artlet SONAME for {rel}")
        missing = required_links.get(rel, set()) - needed
        if missing:
            sys.exit(f"Error: {rel} must link to {', '.join(sorted(missing))}")
        for name in needed - system:
            if "/" in name:
                sys.exit(f"Error: Non-portable dependency in {rel}: {name}")
            if f"lib64/{name}" not in seen:
                pending.add(f"lib64/{name}")

def sha256_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()

# Record AOSP git HEAD revisions for reproducibility without leaking local paths.
aosp_revisions = {}
for proj in ["art", "build/soong", "external/skia", "frameworks/base", "libcore", "system/timezone"]:
    pdir = aosp_dir / proj
    result = subprocess.run(["git", "-C", str(pdir), "rev-parse", "--show-toplevel", "HEAD"],
                            capture_output=True, text=True)
    lines = result.stdout.splitlines()
    # git apply in a subdirectory can skip patches outside its prefix and still succeed.
    if result.returncode == 0 and len(lines) == 2 and pathlib.Path(lines[0]) == pdir.resolve():
        aosp_revisions[proj] = lines[1]
    elif strict:
        sys.exit(f"Error: Cannot verify AOSP Git project and revision: {proj}")

# Record applied patch IDs + SHA-256 digests verified against AOSP tree.
proj_map = {
    "art": "art",
    "build-soong": "build/soong",
    "external-skia": "external/skia",
    "frameworks-base": "frameworks/base",
    "frameworks-native": "frameworks/native",
    "libcore": "libcore",
}
applied_patches = []
verified_groups = set()
if patches_dir.is_dir():
    # Reverse-check one stream so later edits of newly added files are
    # undone before checking the patches which created them.
    for group, rel_proj in proj_map.items():
        files = sorted((patches_dir / group).glob("*.patch"))
        if len(files) < 2 or not (aosp_dir / rel_proj).is_dir():
            continue
        result = subprocess.run(
            ["git", "-C", str(aosp_dir / rel_proj), "apply", "--reverse", "--check", "-"],
            input=b"".join(p.read_bytes() for p in files),
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        if result.returncode == 0:
            verified_groups.add(group)
    for pf in sorted(patches_dir.glob("*/*.patch")):
        group = pf.parent.name
        patch_id = f"{group}/{pf.name}"
        status = "recorded"
        rel_proj = proj_map.get(group)
        if group in verified_groups:
            status = "verified_applied"
        elif rel_proj and (aosp_dir / rel_proj).is_dir():
            r = subprocess.run(
                ["git", "-C", str(aosp_dir / rel_proj), "apply", "--reverse", "--check", str(pf)],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            status = "verified_applied" if r.returncode == 0 else "not_applied"
        if strict and status != "verified_applied":
            sys.exit(f"Error: Patch {patch_id} is not verified ({status}). Check {group} and rebuild.")
        required_patches.discard(patch_id)
        applied_patches.append({
            "id": patch_id,
            "sha256": sha256_file(pf),
            "status": status,
        })

if required_patches:
    sys.exit("Error: Missing required patches: " + ", ".join(sorted(required_patches)))

# Bundle licenses, upstream attribution, and applied patches for compliant redistribution.
licenses_src = patches_dir / "LICENSES"
if licenses_src.is_dir():
    shutil.copytree(licenses_src, pack_dir / "notices/licenses", dirs_exist_ok=True)
if patches_dir.is_dir():
    for pf in sorted(patches_dir.glob("*/*.patch")):
        dst = pack_dir / "notices/patches" / pf.parent.name / pf.name
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(pf, dst)
repo_root = patches_dir.parents[1] if len(patches_dir.parents) >= 2 else patches_dir.parent
root_notice = repo_root / "NOTICE"
if root_notice.is_file():
    shutil.copyfile(root_notice, pack_dir / "NOTICE")
else:
    (pack_dir / "NOTICE").write_text(
        f"Artlet Linux Runtime Pack ({aosp_tag})\n"
        "Derived from the Android Open Source Project (https://android.googlesource.com/, "
        f"tag {aosp_tag}); see manifest.json for exact project revisions and notices/ for "
        "Apache-2.0, OpenJDK (GPLv2 with Classpath Exception), Skia licenses, and applied patches.\n",
        encoding="utf-8",
    )

artlet_version = os.environ.get("ARTLET_VERSION", "").strip().lstrip("vV")
if not artlet_version:
    cmake_file = repo_root / "CMakeLists.txt"
    if cmake_file.is_file():
        m_ver = re.search(r"project\(\s*artlet\s+VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)",
                          cmake_file.read_text(encoding="utf-8", errors="ignore"))
        if m_ver:
            artlet_version = m_ver.group(1)
if not artlet_version:
    artlet_version = "0.1.0"

icu_files = sorted((pack_dir / "com.android.i18n").rglob("icudt*.dat"))
icu_dat = str(icu_files[0].relative_to(pack_dir)) if icu_files else ""
cacerts_dir = pack_dir / "etc" / "security" / "cacerts"
cacert_files = sorted(p for p in cacerts_dir.iterdir() if p.is_file() and p.stat().st_size > 0) if cacerts_dir.is_dir() else []
tz_artifacts = []
if strict:
    if len(icu_files) != 1:
        sys.exit(f"Error: Expected one ICU icudt*.dat file, found {len(icu_files)}")
    require_artifact(icu_dat)
    # Soong's Linux host output only contains the flat tzdata file. Android
    # 17's ZoneInfoDb and ICU open the versioned APEX layout, even on a host.
    tz = require_artifact("com.android.tzdata/etc/tz/tzdata")
    source = aosp_dir / "system/timezone/output_data"
    try:
        version = (source / "version/tz_version").read_text(encoding="ascii").strip()
        iana = (source / "iana/tzdata").read_bytes()
    except OSError as error:
        sys.exit(f"Error: Cannot read AOSP time zone data: {error}")
    if not version.startswith("010.") or tz.read_bytes() != iana:
        sys.exit("Error: Host tzdata does not match the API 37 time zone dataset")
    target = tz.parent / "versioned/10"
    files = {
        "tzdata": tz,
        "tz_version": source / "version/tz_version",
        "tzlookup.xml": source / "android/tzlookup.xml",
        "telephonylookup.xml": source / "android/telephonylookup.xml",
    }
    for name in ("metaZones.res", "timezoneTypes.res", "windowsZones.res", "zoneinfo64.res", "LICENSE"):
        files["icu/" + name] = source / "icu_overlay" / name
    (target / "icu").mkdir(parents=True, exist_ok=True)
    for name, src in files.items():
        if not src.is_file() or not src.stat().st_size:
            sys.exit(f"Error: Missing time zone input: {src}")
        dest = target / name
        shutil.copyfile(src, dest)
        tz_artifacts.append(str(dest.relative_to(pack_dir)))
    if len(cacert_files) < 100:
        sys.exit(f"Error: Expected >= 100 AOSP CA root certs in etc/security/cacerts, found {len(cacert_files)}")
    for font in ("Roboto-Regular.ttf", "DroidSansMono.ttf", "DroidSansFallback.ttf",
                 "font_fallback.xml", "fonts.xml"):
        require_artifact(f"fonts/{font}")
    for jar in bcp_items:
        check_archive(jar, "classes.dex")
    check_archive("framework/framework-res.apk", "AndroidManifest.xml", "resources.arsc")
    check_native_dependencies()
    # The source patch alone does not prove that the host library was rebuilt.
    for library, symbol, feature in [
        ("libnativeloader.so", "ArtletSetNativeBridgeHandleCheck", "opaque NativeBridge handle"),
        ("libart.so", "ArtletCreateCachedClassLoader", "parallel DEX"),
        ("libandroid_artlet.so", "AAssetManager_fromJava", "NDK assets"),
        ("libandroid_artlet.so", "AConfiguration_fromAssetManager", "NDK configuration"),
        ("libandroid_artlet.so", "ALooper_pollOnce", "NDK Looper"),
        ("libandroid_artlet.so", "AChoreographer_postVsyncCallback", "NDK Choreographer"),
        ("libandroid_artlet.so", "artlet_ndk_set_display_clock", "NDK display clock"),
        ("libandroid_artlet.so", "artlet_ndk_signal_refresh", "NDK refresh notifications"),
    ]:
        binary = require_artifact("lib64/" + library)
        symbols = subprocess.run(["readelf", "--dyn-syms", "--wide", "--", str(binary)],
                                 capture_output=True, text=True, env={**os.environ, "LC_ALL": "C"})
        if symbols.returncode or not re.search(
                r"\bFUNC\s+GLOBAL\s+DEFAULT\s+\d+\s+" + symbol + r"$", symbols.stdout, re.M):
            sys.exit(f"Error: Rebuild {library} with {feature} support")

    # Input and its Java queue share the framework's private libinput ABI.
    symbols = subprocess.check_output(["readelf", "--dyn-syms", "--wide", "--",
                                       require_artifact(libandroid_rt_rel)], text=True,
                                      env={**os.environ, "LC_ALL": "C"})
    inputs = set(re.findall(r"\bFUNC\s+GLOBAL\s+DEFAULT\s+\d+\s+"
                            r"(A(?:InputEvent|InputQueue|KeyEvent|MotionEvent)_\w+)$", symbols, re.M))
    if len(inputs) != 64:
        sys.exit(f"Error: Rebuild {jni_target} with NDK input support ({len(inputs)}/64)")

# Record SHA-256 checksums for key runtime binaries, shared libraries, resources, and DEX jars.
key_artifacts = [
    "lib64/libart.so",
    libandroid_rt_rel,
    "lib64/libandroid_artlet.so",
    "lib64/libhwui_artlet.so",
    "lib64/libbase.so",
    "lib64/libnativehelper.so",
    "lib64/libjavacrypto.so",
    "framework/framework-res.apk",
] + list(bcp_items) + tz_artifacts

if strict:
    # Zygote normally preloads these rules from /system/etc/compatconfig.
    # Use the annotations from precisely the JARs shipped on this boot class path.
    config = "etc/compatconfig/bootclasspath.xml"
    (pack_dir / config).parent.mkdir(parents=True, exist_ok=True)
    merger = aosp_dir / "tools/platform-compat/build/process_compat_config.py"
    args = [sys.executable, "-B", merger, "--device-config", pack_dir / config]
    for jar in bcp_items:
        args.extend(["--jar", require_artifact(jar)])
    subprocess.run(args, check=True)
    if ET.parse(pack_dir / config).find("compat-change") is None:
        sys.exit("Error: No platform compatibility changes found in the boot class path")
    key_artifacts.append(config)

artifacts_sha256 = {}
for rel in key_artifacts:
    p = pack_dir / rel
    if strict or p.is_file():
        artifacts_sha256[rel] = sha256_file(p)

# Core host JNI classes registered cleanly via HostRuntime.cpp JNI_OnLoad.
core_native_classes = [
    "android.os.SystemProperties",
    "android.os.SystemClock",
    "android.util.Log",
    "android.util.EventLog",
    "android.os.Parcel",
    "android.os.MessageQueue",
    "android.os.Binder",
    "android.os.FileObserver",
    "com.android.internal.os.ApplicationSharedMemory",
    "com.android.internal.util.VirtualRefBasePtr",
    "android.content.res.ApkAssets",
    "android.content.res.AssetManager",
    "android.content.res.StringBlock",
    "android.content.res.XmlBlock",
    "android.database.CursorWindow",
    "android.database.sqlite.SQLiteConnection",
    "android.database.sqlite.SQLiteGlobal",
    "android.database.sqlite.SQLiteDebug",
    "android.database.sqlite.SQLiteRawStatement",
    "android.text.AndroidCharacter",
    "android.text.Hyphenator",
    "android.util.jar.StrictJarFile",
    "android.animation.PropertyValuesHolder",
    "android.view.KeyCharacterMap",
    "android.view.KeyEvent",
    "android.view.InputDevice",
    "android.view.MotionEvent",
    *(["android.view.InputQueue"] if strict else []),
    "android.view.Surface",
    "android.view.VelocityTracker",
] if has_framework else []

# Skia / HWUI software graphics + Minikin text shaping JNI classes (LayoutlibLoader.cpp).
# Order matters: ColorSpace / Bitmap / Canvas / Paint must register before Graphics
# because register_android_graphics_Graphics calls GetStaticMethodID on ColorSpace (triggering <clinit>).
graphics_native_classes = [
    "android.graphics.Color",
    "android.graphics.ColorSpace",
    "android.graphics.Matrix",
    "android.graphics.Path",
    "android.graphics.PathEffect",
    "android.graphics.PathIterator",
    "android.graphics.PathMeasure",
    "android.graphics.Region",
    "android.graphics.ColorFilter",
    "android.graphics.DrawFilter",
    "android.graphics.MaskFilter",
    "android.graphics.Shader",
    "android.graphics.RenderEffect",
    "android.graphics.Interpolator",
    "android.graphics.Camera",
    "android.graphics.Paint",
    "android.graphics.Bitmap",
    "android.graphics.BitmapFactory",
    "android.graphics.BitmapRegionDecoder",
    "android.graphics.Gainmap",
    "android.graphics.ImageDecoder",
    "android.graphics.drawable.AnimatedImageDrawable",
    "android.graphics.NinePatch",
    "android.graphics.Canvas",
    "android.graphics.CanvasProperty",
    "android.graphics.Picture",
    "android.graphics.RecordingCanvas",
    "android.graphics.RenderNode",
    "android.graphics.HardwareRenderer",
    "android.graphics.HardwareRendererObserver",
    "android.graphics.YuvImage",
    "android.graphics.FontFamily",
    "android.graphics.fonts.Font",
    "android.graphics.fonts.FontFamily",
    "android.graphics.Typeface",
    "android.graphics.text.LineBreaker",
    "android.graphics.text.MeasuredText",
    "android.graphics.text.TextRunShaper",
    "android.graphics.text.GraphemeBreak",
    "android.graphics.drawable.VectorDrawable",
    "android.graphics.drawable.AnimatedVectorDrawable",
    "android.util.PathParser",
    "android.graphics.animation.NativeInterpolatorFactory",
    "android.graphics.animation.RenderNodeAnimator",
    "android.graphics.Graphics",
    "android.graphics.ByteBufferStreamAdaptor",
    "android.graphics.CreateJavaOutputStreamAdaptor",
] if has_framework else []

manifest = {
    "runtimeApiVersion": 1,
    "artletVersion": artlet_version,
    "androidApiLevel": int(api_level),
    "aospTag": aosp_tag,
    "hostAbi": host_abi,
    "capabilities": ["opaque-native-bridge-handles", "ndk-resources", "ndk-frame-callbacks",
                     "ndk-input"] if strict else [],
    "jniTarget": jni_target,
    "libart": "lib64/libart.so",
    "libandroidRuntime": libandroid_rt_rel,
    "frameworkRes": "framework/framework-res.apk",
    "icuDir": "com.android.i18n",
    "icuDataFile": icu_dat,
    "tzdataDir": "com.android.tzdata",
    "fontsDir": "fonts",
    "caCertsDir": "etc/security/cacerts" if cacert_files else "",
    "caCertCount": len(cacert_files),
    "bootclasspath": bcp_items,
    "coreNativeClasses": core_native_classes,
    "graphicsNativeClasses": graphics_native_classes,
    "graphics": (
        {
            "bridgeVersion": 2,
            "backends": ["cpu", "ganesh-gles"],
            "minimumGlesVersion": 300,
            "nativeWindow": True,
            "hardwareBuffer": "host-shared-memory",
        }
        if jni_target == "libandroid_runtime_artlet"
        else {
            "bridgeVersion": 0,
            "backends": ["cpu"],
            "minimumGlesVersion": 0,
            "nativeWindow": False,
            "hardwareBuffer": "none",
        }
    ),
    "extraVmArgs": (
        ["-Xbootclasspath-locations:" + ":".join(bcp_items)] if bcp_items else []
    ),
    "aospRevisions": aosp_revisions,
    "appliedPatches": applied_patches,
    "artifactsSha256": artifacts_sha256,
}
if image_mode == "yes" or (image_mode == "auto" and strict and host_abi == "linux-x86_64"):
    sys.path.insert(0, str(patches_dir.parent / "build"))
    from boot_image import DEX2OAT, add_linux_image
    try:
        add_linux_image(pack_dir, manifest, aosp_dir / DEX2OAT)
    except (OSError, ValueError, RuntimeError, subprocess.CalledProcessError) as error:
        sys.exit(f"Error: Boot image generation failed. {error}")

with (pack_dir / "manifest.json").open("w") as f:
    json.dump(manifest, f, indent=2)
    f.write("\n")

# Linux renameat2(RENAME_EXCHANGE) swaps non-empty directories atomically.
# On success the old pack is inside our staging directory for the EXIT trap.
if dest_dir.is_symlink() or (dest_dir.exists() and not dest_dir.is_dir()):
    sys.exit(f"Error: Unsafe PACK_OUT_DIR: {dest_dir}")
if dest_dir.exists() and any(dest_dir.iterdir()):
    previous = dest_dir / "manifest.json"
    if not previous.is_file() or previous.is_symlink():
        sys.exit(f"Error: Refusing to replace a non-pack directory: {dest_dir}")
    try:
        old = json.loads(previous.read_text())
    except ValueError:
        sys.exit(f"Error: Invalid existing pack manifest: {previous}")
    if (not isinstance(old, dict) or old.get("runtimeApiVersion") != 1
            or old.get("libart") != "lib64/libart.so"):
        sys.exit(f"Error: Unrecognized existing pack: {dest_dir}")
    libc = ctypes.CDLL(None, use_errno=True)
    if not hasattr(libc, "renameat2"):
        sys.exit("Error: Atomic pack replacement requires Linux renameat2")
    AT_FDCWD, RENAME_EXCHANGE = -100, 2
    if libc.renameat2(AT_FDCWD, os.fsencode(pack_dir), AT_FDCWD, os.fsencode(dest_dir),
                      RENAME_EXCHANGE) != 0:
        sys.exit(f"Error: Cannot exchange pack directories: {os.strerror(ctypes.get_errno())}")
else:
    pack_dir.rename(dest_dir)
PY

echo "Assembled Artlet Runtime Pack at: $DEST_DIR"
du -sh -- "$DEST_DIR"
cat -- "$DEST_DIR/manifest.json"
