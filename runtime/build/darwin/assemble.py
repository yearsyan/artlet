#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Publish a relocatable, Darwin Runtime Pack. No DYLD overrides needed."""
import argparse
import hashlib
import json
import os
import re
from pathlib import Path
import shutil
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
CONFIG = HERE.parents[1] / "manifests/android-17.0.0_r2-darwin-arm64.json"
LIBRARIES = ("libart17.dylib", "libnativehelper.dylib", "libicuuc.dylib", "libicui18n.dylib",
             "libicu.dylib", "libopenjdkjvm.dylib", "libandroidio.dylib", "libicu_jni.so",
             "libjavacore.so", "libopenjdk.so", "libandroid_runtime_artlet.dylib",
             "libandroid_artlet.dylib", "libjavacrypto.dylib", "libEGL.dylib", "libGLESv2.dylib")
NOTICES = {"NOTICE", "COPYING", "LICENCE", "LICENSE", "LICENSE.txt", "LICENSE.md",
           "LICENSE.TXT", "README.ijg", "FTL.TXT", "PATENTS"}


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def trust_store_digest(directory):
    digest = hashlib.sha256()
    for path in sorted(directory.glob("*")):
        if not re.fullmatch(r"[0-9a-f]{8}\.\d+", path.name) or not path.is_file():
            raise ValueError("Unexpected CA file " + path.name)
        digest.update(f"{path.name} {sha256(path)}\n".encode())
    return digest.hexdigest()


def check_image(path):
    subprocess.run(["lipo", "-verify_arch", "arm64", path], check=True)
    if path.name == "libandroid_artlet.dylib":
        required = {"_AAssetManager_fromJava", "_AConfiguration_fromAssetManager",
                    "_ALooper_pollOnce", "_AChoreographer_postVsyncCallback",
                    "_artlet_ndk_set_display_clock", "_artlet_ndk_signal_refresh"}
        exports = subprocess.check_output(["nm", "-gUj", path], text=True).splitlines()
        if not required.issubset(exports):
            raise ValueError(f"{path}: missing NDK exports {sorted(required.difference(exports))}")
        deps = subprocess.check_output(["otool", "-L", path], text=True)
        if "@rpath/libandroid_runtime_artlet.dylib " not in deps:
            raise ValueError(f"{path}: missing framework dependency")
    if path.name == "libandroid_runtime_artlet.dylib":
        # An older link recipe can produce a valid Mach-O with dead-stripped
        # Looper and Metal hooks. The guest bridge looks these up by name.
        required = {"_artlet_ALooper_" + name for name in (
            "forThread", "prepare", "acquire", "release", "pollOnce", "pollAll",
            "wake", "addFd", "removeFd")}
        required.add("_artlet_hwui_set_metal_frame_callback")
        exports = subprocess.check_output(["nm", "-gUj", path], text=True).splitlines()
        missing = required.difference(exports)
        if missing:
            raise ValueError(f"{path}: missing runtime exports {sorted(missing)}")
        inputs = {name for name in exports if name.startswith(
            ("_AInputEvent_", "_AInputQueue_", "_AKeyEvent_", "_AMotionEvent_"))}
        if len(inputs) != 64:
            raise ValueError(f"{path}: missing NDK input exports ({len(inputs)}/64)")
    commands = subprocess.check_output(["otool", "-l", path], text=True)
    for command in commands.split("cmd LC_RPATH")[1:]:
        if command.split("path ", 1)[1].split(" (offset", 1)[0] != "@loader_path":
            raise ValueError(f"{path}: unexpected run path")
    for line in subprocess.check_output(["otool", "-L", path], text=True).splitlines()[1:]:
        dep = line.strip().split(" (compatibility version")[0]
        if dep.startswith(("/usr/lib/", "/System/Library/")):
            continue
        if not dep.startswith(("@loader_path/", "@rpath/")) or dep.split("/", 1)[1] not in LIBRARIES:
            raise ValueError(f"{path}: unexpected dependency {dep}")


def install_boot_image(inputs, pack, jars):
    metadata_file = inputs / "boot-image.json"
    image_dir = inputs / "boot/arm64"
    if not metadata_file.exists() and not (inputs / "boot").exists():
        return None
    if not metadata_file.is_file() or not image_dir.is_dir():
        raise ValueError("Incomplete Darwin boot image")
    metadata = json.loads(metadata_file.read_text())
    if (metadata.get("compilerFilter") != "verify" or
            metadata.get("dexLocationMode") != "basename" or
            not re.fullmatch("[0-9a-f]{64}", metadata.get("dex2oatSha256", ""))):
        raise ValueError("Unexpected Darwin boot image format")
    bases = ["boot"] + ["boot-" + Path(jar).stem for jar in jars[1:]]
    expected = {base + ext for base in bases for ext in (".art", ".oat", ".vdex")}
    files = list(image_dir.iterdir())
    if ({p.name for p in files} != expected or
            any(not p.is_file() or not p.stat().st_size for p in files)):
        raise ValueError("Incomplete Darwin boot image")
    shutil.copytree(image_dir, pack / "boot/arm64")
    return metadata


def assemble(work, pack, verify_image=check_image):
    source = work / "source"
    config = json.loads(CONFIG.read_text())
    if config != json.loads((source / "inputs.json").read_text()):
        raise ValueError("AOSP input list and selected manifest differ")
    inputs = source / "input"
    (pack / "lib64").mkdir()
    for name in LIBRARIES:
        lib = work / "obj" / name
        verify_image(lib)
        shutil.copy2(lib, pack / "lib64" / name)
    (pack / "bootclasspath").mkdir()
    bcp = []
    for jar in config["bootJars"]:
        rel = "bootclasspath/" + jar
        shutil.copy2(inputs / jar, pack / rel)
        bcp.append(rel)
    for directory in ("com.android.i18n", "com.android.tzdata", "framework", "fonts", "etc/compatconfig"):
        if not (inputs / directory).is_dir():
            raise ValueError("Missing input directory " + directory)
        shutil.copytree(inputs / directory, pack / directory)
    if not (pack / "framework/framework-res.apk").is_file():
        raise ValueError("Missing framework-res.apk")
    for rel, expected in config["dataSha256"].items():
        if not (pack / rel).is_file():
            raise ValueError("Missing input " + rel)
        if sha256(pack / rel) != expected:
            raise ValueError("Unexpected input " + rel)
    tz = pack / "com.android.tzdata/etc/tz/versioned/10"
    for rel in ("tzdata", "tz_version", "tzlookup.xml", "telephonylookup.xml",
                "icu/zoneinfo64.res", "icu/metaZones.res", "icu/timezoneTypes.res",
                "icu/windowsZones.res"):
        if not (tz / rel).is_file():
            raise ValueError("Missing timezone file " + rel)
    # Conscrypt and NetworkSecurityConfig both use ANDROID_ROOT/etc/security.
    trusted = source / "aosp/system/ca-certificates/files"
    if not trusted.is_dir() or trust_store_digest(trusted) != config["caCertificatesSha256"]:
        raise ValueError("Missing or unexpected AOSP CA certificates")
    shutil.copytree(trusted, pack / "etc/security/cacerts")
    for project in config["projects"]:
        for path in (source / "aosp" / project).rglob("*"):
            if path.name in NOTICES and path.is_file():
                dest = pack / "notices" / path.relative_to(source)
                dest.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(path, dest)
    (pack / "notices/art-darwin").mkdir(parents=True)
    for name in ("NOTICE", "LICENSE"):
        shutil.copyfile(HERE / "ref" / name, pack / "notices/art-darwin" / name)
    (pack / "notices/angle").mkdir()
    shutil.copyfile(work / "angle/LICENSE", pack / "notices/angle/LICENSE")
    licenses_dir = HERE.parents[1] / "patches/LICENSES"
    if licenses_dir.is_dir():
        shutil.copytree(licenses_dir, pack / "notices/licenses")
    for name in ("art17-darwin.patch", "libcore-native.patch", "openjdk-darwin.patch",
                 "skia-darwin.patch", "framework-darwin.patch", "graphics-darwin.patch",
                 "activity-darwin.patch", "jit-darwin.patch", "daemon-park.patch",
                 "hwui-darwin.patch", "iosurface-darwin.patch", "native-bridge.patch",
                 "boot-image.patch"):
        dst = pack / "notices/patches/darwin" / name
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(HERE / "patches" / name, dst)
    for name in ("art/0001-host-boot-image-basenames.patch",
                 "art/0002-host-native-bridge-handles.patch",
                 "art/0003-host-parallel-dex.patch",
                 "frameworks-base/0005-artlet-host-hwui-gl.patch",
                 "frameworks-base/0006-host-surface-canvas-rgba.patch",
                 "frameworks-base/0010-host-hwui-dmabuf.patch",
                 "frameworks-base/0011-host-hwui-buffer-drawable.patch",
                 "frameworks-base/0012-host-hwui-egl-sharing.patch",
                 "frameworks-base/0013-host-webview-single-process.patch",
                 "frameworks-base/0014-host-webview-functor.patch",
                 "external-skia/0001-artlet-host-ganesh-gl.patch"):
        dst = pack / "notices/patches" / name
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(HERE.parents[1] / "patches" / name, dst)
    shutil.copyfile(HERE / "NOTICE", pack / "NOTICE")
    artlet_version = os.environ.get("ARTLET_VERSION", "").strip().lstrip("vV")
    if not artlet_version:
        cmake_file = HERE.parents[2] / "CMakeLists.txt"
        if cmake_file.is_file():
            m_ver = re.search(r"project\(\s*artlet\s+VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)",
                              cmake_file.read_text(encoding="utf-8", errors="ignore"))
            if m_ver:
                artlet_version = m_ver.group(1)
    if not artlet_version:
        artlet_version = "0.1.0"
    boot_image = install_boot_image(inputs, pack, config["bootJars"])
    manifest = {
        "runtimeApiVersion": 1,
        "artletVersion": artlet_version,
        "androidApiLevel": config["androidApiLevel"],
        "aospTag": config["aospTag"],
        "hostAbi": config["hostAbi"],
        "capabilities": ["dex", "headless-apk", "software-graphics", "offscreen-activity",
                         "gpu-hwui", "arm64-native-bridge", "opaque-native-bridge-handles",
                         "boot-image-verify", "ndk-resources", "ndk-frame-callbacks", "ndk-input"],
        "graphics": {"bridgeVersion": 2, "backends": ["cpu", "ganesh-gles"],
                     "minimumGlesVersion": 300, "nativeWindow": True,
                     "hardwareBuffer": "host-shared-memory",
                     "windowSharing": "iosurface-metal-v1",
                     "eglPlatform": "angle_metal", "angleRelease": "chromium-7151_rev1"},
        "jniTarget": "libandroid_runtime_artlet",
        "libart": "lib64/libart17.dylib",
        "libandroidRuntime": "lib64/libandroid_runtime_artlet.dylib",
        "frameworkRes": "framework/framework-res.apk",
        "icuDir": "com.android.i18n",
        "icuDataFile": "com.android.i18n/etc/icu/icudt78l.dat",
        "tzdataDir": "com.android.tzdata",
        "fontsDir": "fonts",
        "bootclasspath": bcp,
        "coreNativeClasses": [
            "android.os.SystemProperties",
            "android.os.SystemClock",
            "android.util.Log",
            "android.util.EventLog",
            "android.os.Binder",
            "android.os.Parcel",
            "android.os.MessageQueue",
            "com.android.internal.os.ApplicationSharedMemory",
            "android.app.PropertyInvalidatedCache",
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
            "android.view.KeyEvent",
            "android.view.KeyCharacterMap",
            "android.view.MotionEvent",
            "android.view.InputQueue",
            "android.view.VelocityTracker",
            "android.text.AndroidCharacter",
            "android.text.Hyphenator",
            "android.animation.PropertyValuesHolder",
        ],
        "graphicsNativeClasses": re.findall(
            r'^GRAPHICS_(?:JNI|GLOBAL)\(\w+, "([\w.]+)"\)$',
            (HERE / "graphics/registrations.inc").read_text(), re.MULTILINE),
        "jitFeatures": ["scalar-loops", "array-access", "instance-fields", "declaring-class-statics",
                        "quick-invokes", "class-init", "allocation", "type-checks", "exceptions",
                        "monitors", "method-handles", "jni-stubs", "tiered-jit", "inlining",
                        "deoptimization", "osr", "neon"],
        "extraVmArgs": ["-Xusejit:true", "-Xjitwarmupthreshold:512", "-Xgc:SS", "-Xms16m", "-Xmx256m",
                        "-Xbootclasspath-locations:" + ":".join(bcp)],
        "aospRevisions": {k: v["revision"] for k, v in config["projects"].items()},
        "appliedPatches": [{"id": "darwin/" + name, "sha256": sha256(HERE / "patches" / name)}
                           for name in ("art17-darwin.patch", "libcore-native.patch",
                                        "openjdk-darwin.patch", "skia-darwin.patch",
                                        "framework-darwin.patch", "graphics-darwin.patch",
                                        "activity-darwin.patch", "jit-darwin.patch",
                                        "daemon-park.patch", "hwui-darwin.patch",
                                        "iosurface-darwin.patch", "native-bridge.patch",
                                        "boot-image.patch")]
                          + [{"id": name, "sha256": sha256(HERE.parents[1] / "patches" / name)}
                             for name in ("art/0001-host-boot-image-basenames.patch",
                                          "art/0002-host-native-bridge-handles.patch",
                                          "art/0003-host-parallel-dex.patch",
                                          "frameworks-base/0005-artlet-host-hwui-gl.patch",
                                          "frameworks-base/0011-host-hwui-buffer-drawable.patch",
                                          "frameworks-base/0012-host-hwui-egl-sharing.patch",
                                          "frameworks-base/0013-host-webview-single-process.patch",
                                          "frameworks-base/0014-host-webview-functor.patch",
                                          "frameworks-base/0006-host-surface-canvas-rgba.patch",
                                          "external-skia/0001-artlet-host-ganesh-gl.patch")],
        "artifactsSha256": {p.relative_to(pack).as_posix(): sha256(p)
                            for p in sorted(pack.rglob("*")) if p.is_file()},
    }
    if boot_image is not None:
        manifest["bootImage"] = boot_image
        manifest["extraVmArgs"].append("-Ximage:boot/boot.art")
    (pack / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("work", type=Path)
    parser.add_argument("dest", type=Path)
    args = parser.parse_args()
    if args.dest.exists() or args.dest.is_symlink():
        parser.error("Use a new pack directory to keep existing runtimes intact")
    args.dest.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.dest.parent) as tmp:
        staging = Path(tmp) / "pack"
        staging.mkdir()
        assemble(args.work, staging)
        staging.rename(args.dest)
    print("Built", args.dest)


if __name__ == "__main__":
    main()
