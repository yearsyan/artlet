"""Integration checks against a built API 37 tree. Only temporary copies are modified."""

import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import xml.etree.ElementTree as ET
from unittest import SkipTest


def check_relocated_image(source, repo, root, pack, manifest):
    """Start ART away from both the original pack path and the current directory."""
    moved = pack.rename(root / "relocated runtime")
    probe = repo / "probes/BootImageProbe.java"
    d8 = (source / "out/host/linux-x86/bin/d8").resolve()
    # Use the pinned tree's JDK. A distro JRE may be too old for Soong's D8 wrapper.
    jdk = source / "prebuilts/jdk/jdk21/linux-x86"
    tools = dict(os.environ, JAVA_HOME=str(jdk), PATH=str(jdk / "bin") + os.pathsep + os.environ["PATH"])
    subprocess.run([jdk / "bin/javac", "--release", "11", "-d", root, probe], check=True)
    subprocess.run([d8, "--min-api", "30", "--output", root, root / "BootImageProbe.class"],
                   env=tools, check=True)
    bcp = ":".join(str(moved / f) for f in manifest["bootclasspath"])
    env = dict(os.environ, ANDROID_ROOT=str(moved), ANDROID_ART_ROOT=str(moved),
               ANDROID_DATA=str(root), LD_LIBRARY_PATH=str(moved / "lib64"),
               ANDROID_I18N_ROOT=str(moved / "com.android.i18n"),
               ANDROID_TZDATA_ROOT=str(moved / "com.android.tzdata"))
    cmd = [moved / "bin/dalvikvm", "-verbose:startup", "-Xbootclasspath:" + bcp,
           "-Xbootclasspath-locations:" + bcp, "-Ximage:" + str(moved / "boot/boot.art"),
           "-cp", "classes.dex", "BootImageProbe"]

    def run_vm(marker):
        proc = subprocess.run(cmd, cwd=root, env=env, text=True, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, timeout=30)
        assert proc.returncode == 0 and marker in proc.stdout, proc.stdout[-4000:]
        assert "BOOT_RESOURCES_PASS" in proc.stdout, proc.stdout[-4000:]

    run_vm("InitFromBootImage exiting")
    (moved / "boot").rename(root / "disabled")
    run_vm("ClassLinker::InitFromCompiler exiting")
    (root / "disabled").rename(moved / "boot")
    moved.rename(pack)


def test_assemble_pack():
    if not os.environ.get("AOSP_WORK_DIR"):
        raise SkipTest("Set AOSP_WORK_DIR to a built API 37 checkout")
    source = Path(os.environ["AOSP_WORK_DIR"]).resolve()
    repo = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory(prefix="artlet-pack-test-") as tmp:
        root = Path(tmp)
        aosp = root / "aosp"
        pack = root / "runtime pack"
        for name in ("build", "patches", "manifests"):
            shutil.copytree(repo / name, root / name)

        # Shadow only the directories we need to perturb. Leave the build tree read-only.
        host = Path("out/host/linux-x86")
        libs = aosp / host / "lib64"
        libs.mkdir(parents=True)
        prebuilts = aosp / "prebuilts"
        prebuilts.symlink_to(source / "prebuilts")
        for name in ("art", "build", "external", "frameworks", "libcore", "system", "tools", "out/target", "out/soong",
                     host / "bin", host / "com.android.i18n"):
            (aosp / name).symlink_to(source / name)
        tz_host = host / "com.android.tzdata"
        shutil.copytree(source / tz_host, aosp / tz_host)
        for lib in (source / host / "lib64").glob("*.so*"):
            (libs / lib.name).symlink_to(lib)
        jars = aosp / host / "framework"
        jars.mkdir()
        for jar in (source / host / "framework").glob("*-hostdex.jar"):
            (jars / jar.name).symlink_to(jar)

        def run(error=None, destination=pack, options=()):
            result = subprocess.run(
                ["bash", root / "build/assemble-pack.sh", *options], cwd=root, text=True, capture_output=True,
                env={**os.environ, "AOSP_WORK_DIR": str(aosp), "PACK_OUT_DIR": str(destination)},
            )
            assert not list(root.glob(".artlet-pack.*")), "Staging directory leaked"
            if error is None:
                assert result.returncode == 0, result.stderr
            else:
                assert result.returncode != 0 and error in result.stderr, result.stderr
                assert pack.stat().st_ino == original_inode
                assert (pack / "manifest.json").read_bytes() == manifest
                assert (pack / "lib64/libhwui_artlet.so").stat().st_size > 0

        run()
        original_inode = pack.stat().st_ino
        manifest = (pack / "manifest.json").read_bytes()
        metadata = json.loads(manifest)
        assert metadata["jniTarget"] == "libandroid_runtime_artlet"
        assert "opaque-native-bridge-handles" in metadata["capabilities"]
        assert "ndk-resources" in metadata["capabilities"]
        assert "ndk-frame-callbacks" in metadata["capabilities"]
        assert "ndk-input" in metadata["capabilities"]
        assert metadata["graphics"]["hardwareBuffer"] == "host-shared-memory"
        assert "android.view.InputQueue" in metadata["coreNativeClasses"]
        assert "lib64/libandroid_artlet.so" in metadata["artifactsSha256"]
        assert any(p["id"] == "art/0003-host-parallel-dex.patch" and p["status"] == "verified_applied"
                   for p in metadata["appliedPatches"])
        assert metadata["bootclasspath"][0] == "bootclasspath/core-oj-hostdex.jar"
        config = "etc/compatconfig/bootclasspath.xml"
        assert metadata["artifactsSha256"][config] == hashlib.sha256((pack / config).read_bytes()).hexdigest()
        rule = ET.parse(pack / config).find("compat-change[@name='PENDING_INTENT_EXPLICIT_MUTABILITY_REQUIRED']")
        assert rule is not None and rule.get("enableAfterTargetSdk") == "30"
        sdk = "bootclasspath/framework-sdkextensions.jar"
        assert metadata["bootclasspath"].count(sdk) == 1
        assert sdk in metadata["artifactsSha256"]
        ext = "bootclasspath/ext.jar"
        assert metadata["bootclasspath"].count(ext) == 1
        assert ext in metadata["artifactsSha256"]
        for extra_jar in (
            "bootclasspath/framework-connectivity-t.jar",
            "bootclasspath/framework-profiling.jar",
            "bootclasspath/framework-mediaprovider.jar",
            "bootclasspath/framework-graphics.jar",
            "bootclasspath/framework-tethering.jar",
            "bootclasspath/framework-location.jar",
            "bootclasspath/framework-bluetooth.jar",
            "bootclasspath/framework-wifi.jar",
            "bootclasspath/framework-nfc.jar",
            "bootclasspath/framework-telecom.jar",
            "bootclasspath/org.apache.http.legacy.jar",
        ):
            assert metadata["bootclasspath"].count(extra_jar) == 1
            assert extra_jar in metadata["artifactsSha256"]
        assert "android.os.FileObserver" in metadata["coreNativeClasses"]
        assert "android.view.Surface" in metadata["coreNativeClasses"]
        assert "android.graphics.HardwareRendererObserver" in metadata["graphicsNativeClasses"]
        assert "android.graphics.animation.RenderNodeAnimator" in metadata["graphicsNativeClasses"]
        assert metadata["graphicsNativeClasses"].count("android.graphics.drawable.AnimatedImageDrawable") == 1
        assert "android.graphics.drawable.AnimatedVectorDrawable" in metadata["graphicsNativeClasses"]
        assert metadata["graphics"]["bridgeVersion"] == 2
        assert "ganesh-gles" in metadata["graphics"]["backends"]
        assert metadata["graphics"]["nativeWindow"] is True
        assert "external/skia" in metadata["aospRevisions"]
        assert "system/timezone" in metadata["aospRevisions"]
        tz = Path(metadata["tzdataDir"]) / "etc/tz"
        versioned = tz / "versioned/10"
        assert (pack / versioned / "tzdata").read_bytes() == (pack / tz / "tzdata").read_bytes()
        for name in ("tzdata", "tz_version", "tzlookup.xml", "telephonylookup.xml",
                     "icu/metaZones.res", "icu/timezoneTypes.res", "icu/windowsZones.res",
                     "icu/zoneinfo64.res"):
            rel = versioned / name
            assert metadata["artifactsSha256"][str(rel)] == hashlib.sha256((pack / rel).read_bytes()).hexdigest()
        assert all(p["status"] == "verified_applied" for p in metadata["appliedPatches"])

        assert metadata["bootImage"]["dexLocationMode"] == "basename"
        assert metadata["bootImage"]["compilerFilter"] == "verify"
        assert metadata["extraVmArgs"].count("-Ximage:boot/boot.art") == 1
        images = [name for name in metadata["artifactsSha256"] if name.startswith("boot/x86_64/")]
        assert len(images) == 3 * len(metadata["bootclasspath"])
        for name in images:
            assert metadata["artifactsSha256"][name] == hashlib.sha256((pack / name).read_bytes()).hexdigest()
        check_relocated_image(source, repo, root, pack, metadata)

        # A stale Soong host output must not be paired with a different ICU overlay.
        flat = aosp / tz_host / "etc/tz/tzdata"
        flat.write_bytes(b"stale")
        run("Host tzdata does not match")
        shutil.copyfile(source / tz_host / "etc/tz/tzdata", flat)

        # Failure must leave the published image intact. Explicit opt-out needs no compiler.
        prebuilts.unlink()
        run("Missing matching host dex2oat64")
        plain = root / "plain"
        run(destination=plain, options=("--no-boot-image",))
        info = json.loads((plain / "manifest.json").read_text())
        assert "bootImage" not in info and not (plain / "boot").exists()
        assert not any(opt.startswith("-Ximage:") for opt in info["extraVmArgs"])
        prebuilts.symlink_to(source / "prebuilts")

        # Even a stale ordinary Host library must never trigger a fallback.
        old_jni = libs / "libandroid_runtime.so"
        if not old_jni.exists():
            old_jni.symlink_to(source / host / "lib64/libandroid_runtime_artlet.so")
        for name in ("libandroid_runtime_artlet.so", "libandroid_artlet.so",
                     "libhwui_artlet.so", "libart.so", "libbinder.so"):
            (libs / name).unlink()
            run(name)
            (libs / name).symlink_to(source / host / "lib64" / name)

        loader = libs / "libnativeloader.so"
        loader.unlink()
        loader.symlink_to(libs / "libnativebridge.so")
        run("opaque NativeBridge handle support")
        loader.unlink()
        loader.symlink_to(source / host / "lib64" / loader.name)

        jni = libs / "libandroid_runtime_artlet.so"
        jni.unlink()
        jni.symlink_to(libs / "libart.so")
        run("SONAME")
        jni.unlink()
        jni.symlink_to(source / host / "lib64" / jni.name)

        libs.rename(root / "saved")
        libs.mkdir()
        run("libart.so")
        libs.rmdir()
        (root / "saved").rename(libs)

        jar = jars / "core-oj-hostdex.jar"
        jar.unlink()
        run(jar.name)
        jar.write_bytes(b"truncated")
        run("Invalid archive")
        jar.unlink()
        jar.symlink_to(source / host / "framework" / jar.name)

        patch = root / "patches/frameworks-base/0002-systemfonts-host-dir.patch"
        original = patch.read_bytes()
        patch.unlink()
        run(patch.name)
        patch.write_bytes(original.replace(b"artlet.fonts_dir", b"unapplied.fonts_dir"))
        run("not_applied")
        patch.write_bytes(original)

        # A broken, non-mandatory input reaches cp after preflight.
        broken = libs / "broken.so"
        broken.symlink_to(root / "absent")
        run("broken.so")
        broken.unlink()

        unrelated = root / "unrelated"
        unrelated.mkdir()
        (unrelated / "keep").write_text("untouched")
        run("non-pack", unrelated)
        assert (unrelated / "keep").read_text() == "untouched"
        alias = root / "alias"
        alias.symlink_to(pack)
        run("Unsafe PACK_OUT_DIR", alias)
        assert alias.is_symlink()

        run()
        assert pack.stat().st_ino != original_inode
        assert (pack / "manifest.json").read_bytes() == manifest


if __name__ == "__main__":
    try:
        test_assemble_pack()
    except SkipTest as exc:
        raise SystemExit(str(exc))
    print("Runtime Pack assembly checks passed.")
