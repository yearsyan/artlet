"""Test the Darwin pack layout without needing an Apple toolchain."""
import hashlib
import importlib.util
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

SCRIPT = Path(__file__).resolve().parents[1] / "build/darwin/assemble.py"
SPEC = importlib.util.spec_from_file_location("darwin_pack", SCRIPT)
builder = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(builder)


class DarwinExportTest(unittest.TestCase):
    def test_boot_image_default_and_overrides(self):
        spec = importlib.util.spec_from_file_location("darwin_export", SCRIPT.with_name("export.py"))
        exporter = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(exporter)
        parser = exporter.argument_parser()
        inputs = ["tree", "pack", "darwin.tar.gz"]
        self.assertTrue(parser.parse_args(inputs).boot_image)
        self.assertTrue(parser.parse_args([*inputs, "--boot-image"]).boot_image)
        self.assertFalse(parser.parse_args([*inputs, "--no-boot-image"]).boot_image)


class DarwinPackTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.work = Path(tmp.name) / "work tree"
        self.pack = Path(tmp.name) / "output pack"
        self.pack.mkdir()
        self.source = self.work / "source"
        self.inputs = self.source / "input"
        self.inputs.mkdir(parents=True)
        obj = self.work / "obj"
        obj.mkdir()
        (self.work / "angle").mkdir()
        (self.work / "angle/LICENSE").write_text("ANGLE")
        for name in builder.LIBRARIES:
            (obj / name).write_text("fake Mach-O")
        self.config = json.loads(builder.CONFIG.read_text())
        (self.inputs / "framework").mkdir()
        (self.inputs / "framework/framework-res.apk").write_bytes(b"test")
        (self.inputs / "etc/compatconfig").mkdir(parents=True)
        (self.inputs / "etc/compatconfig/bootclasspath.xml").write_text("<config/>")
        for name in self.config["bootJars"]:
            (self.inputs / name).write_text("fixture")
        for name in self.config["dataSha256"]:
            path = self.inputs / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b"test")
            self.config["dataSha256"][name] = hashlib.sha256(b"test").hexdigest()
        tz = self.inputs / "com.android.tzdata/etc/tz/versioned/10"
        (tz / "icu").mkdir(parents=True)
        for name in ("tzdata", "tz_version", "tzlookup.xml", "telephonylookup.xml",
                     "icu/zoneinfo64.res", "icu/metaZones.res", "icu/timezoneTypes.res",
                     "icu/windowsZones.res"):
            (tz / name).write_bytes(b"test")
        self.trusted = self.source / "aosp/system/ca-certificates/files"
        self.trusted.mkdir(parents=True)
        (self.trusted / "01234567.0").write_bytes(b"fixture certificate")
        self.config["caCertificatesSha256"] = builder.trust_store_digest(self.trusted)
        cfg = self.work / "manifest.json"
        cfg.write_text(json.dumps(self.config))
        (self.source / "inputs.json").write_text(cfg.read_text())
        override = patch.object(builder, "CONFIG", cfg)
        override.start()
        self.addCleanup(override.stop)

    def assemble(self):
        builder.assemble(self.work, self.pack, verify_image=lambda path: None)

    def test_darwin_manifest(self):
        self.assemble()
        manifest = json.loads((self.pack / "manifest.json").read_text())
        self.assertNotIn(str(self.work), json.dumps(manifest))
        self.assertEqual(manifest["hostAbi"], "darwin-arm64")
        self.assertIn("etc/compatconfig/bootclasspath.xml", manifest["artifactsSha256"])
        for name in (
            "framework-connectivity-t", "framework-profiling", "framework-mediaprovider",
            "framework-graphics", "framework-tethering", "framework-location",
            "framework-bluetooth", "framework-wifi", "framework-nfc",
            "framework-telecom", "org.apache.http.legacy",
        ):
            rel = f"bootclasspath/{name}.jar"
            self.assertEqual(manifest["bootclasspath"].count(rel), 1)
            self.assertIn(rel, manifest["artifactsSha256"])
        self.assertEqual(manifest["capabilities"], [
            "dex", "headless-apk", "software-graphics", "offscreen-activity", "gpu-hwui",
            "arm64-native-bridge", "opaque-native-bridge-handles", "boot-image-verify",
            "ndk-resources", "ndk-frame-callbacks", "ndk-input",
        ])
        self.assertNotIn("bootImage", manifest)
        self.assertIn("android.view.InputQueue", manifest["coreNativeClasses"])
        self.assertFalse(any(opt.startswith("-Ximage:") for opt in manifest["extraVmArgs"]))
        for key in ("libandroidRuntime", "frameworkRes"):
            self.assertIn(manifest[key], manifest["artifactsSha256"])
        self.assertIn("lib64/libjavacrypto.dylib", manifest["artifactsSha256"])
        self.assertIn("lib64/libandroid_artlet.dylib", manifest["artifactsSha256"])
        self.assertEqual(manifest["graphics"]["backends"], ["cpu", "ganesh-gles"])
        self.assertTrue(manifest["graphics"]["nativeWindow"])
        self.assertEqual(manifest["graphics"]["hardwareBuffer"], "host-shared-memory")
        self.assertEqual(manifest["graphics"]["bridgeVersion"], 2)
        self.assertEqual(manifest["graphics"]["eglPlatform"], "angle_metal")
        for lib in ("lib64/libEGL.dylib", "lib64/libGLESv2.dylib", "notices/angle/LICENSE"):
            self.assertIn(lib, manifest["artifactsSha256"])
        for cls in ("android.graphics.RecordingCanvas", "android.view.Surface",
                    "android.graphics.HardwareRendererObserver"):
            self.assertIn(cls, manifest["graphicsNativeClasses"])
        self.assertEqual(manifest["fontsDir"], "fonts")
        for name in ("font_fallback.xml", "fonts.xml", "Roboto-Regular.ttf", "DroidSansMono.ttf",
                     "DroidSansFallback.ttf", "RobotoFlex-Regular.ttf"):
            key = "fonts/" + name
            self.assertEqual(manifest["artifactsSha256"][key], self.config["dataSha256"][key])
        graphics = manifest["graphicsNativeClasses"]
        self.assertEqual(len(set(graphics)), len(graphics))
        for cls in ("Bitmap", "Canvas", "Paint", "Typeface", "RenderNode", "text.LineBreaker"):
            self.assertIn("android.graphics." + cls, graphics)
        patches = {p["id"]: p["sha256"] for p in manifest["appliedPatches"]}
        for name in ("openjdk-darwin.patch", "skia-darwin.patch", "boot-image.patch"):
            source = SCRIPT.parent / "patches" / name
            self.assertEqual(patches["darwin/" + name], hashlib.sha256(source.read_bytes()).hexdigest())
        for shared in ("art/0001-host-boot-image-basenames.patch", "art/0002-host-native-bridge-handles.patch",
                       "art/0003-host-parallel-dex.patch"):
            patch_file = SCRIPT.parents[2] / "patches" / shared
            self.assertEqual(patches[shared], hashlib.sha256(patch_file.read_bytes()).hexdigest())
        self.assertIn("darwin/graphics-darwin.patch", patches)
        self.assertIn("darwin/activity-darwin.patch", [p["id"] for p in manifest["appliedPatches"]])
        self.assertIn("etc/security/cacerts/01234567.0", manifest["artifactsSha256"])
        for cls in ("android.database.CursorWindow", "android.database.sqlite.SQLiteConnection",
                    "android.view.MotionEvent", "android.view.KeyEvent", "android.view.KeyCharacterMap"):
            self.assertIn(cls, manifest["coreNativeClasses"])
        self.assertIn("android.graphics.ImageDecoder", graphics)
        self.assertIn("android.os.Parcel", manifest["coreNativeClasses"])
        self.assertIn("android.content.res.AssetManager", manifest["coreNativeClasses"])
        self.assertIn("bootclasspath/framework.jar", manifest["bootclasspath"])
        self.assertEqual(manifest["bootclasspath"][0], "bootclasspath/core-oj-hostdex.jar")
        self.assertIn("-Xbootclasspath-locations:" + ":".join(manifest["bootclasspath"]),
                      manifest["extraVmArgs"])
        self.assertEqual(set(manifest["jitFeatures"]),
                         {"scalar-loops", "array-access", "instance-fields", "declaring-class-statics",
                          "quick-invokes", "class-init", "allocation", "type-checks", "exceptions",
                          "monitors", "method-handles", "jni-stubs", "tiered-jit", "inlining",
                          "deoptimization", "osr", "neon"})
        self.assertIn("-Xusejit:true", manifest["extraVmArgs"])
        self.assertNotIn("-Xint", manifest["extraVmArgs"])
        self.assertNotIn("-Xusejit:false", manifest["extraVmArgs"])
        self.assertIn("darwin/jit-darwin.patch", [p["id"] for p in manifest["appliedPatches"]])
        self.assertIn("darwin/daemon-park.patch", [p["id"] for p in manifest["appliedPatches"]])
        self.assertIn("darwin/native-bridge.patch", [p["id"] for p in manifest["appliedPatches"]])
        self.assertIn("darwin/iosurface-darwin.patch", [p["id"] for p in manifest["appliedPatches"]])
        self.assertEqual(manifest["graphics"]["windowSharing"], "iosurface-metal-v1")
        self.assertIn("darwin/hwui-darwin.patch", [p["id"] for p in manifest["appliedPatches"]])
        self.assertIn("external/vixl", manifest["aospRevisions"])
        self.assertIn(manifest["libart"], manifest["artifactsSha256"])
        files = {p.relative_to(self.pack).as_posix(): hashlib.sha256(p.read_bytes()).hexdigest()
                 for p in self.pack.rglob("*") if p.is_file() and p.name != "manifest.json"}
        self.assertEqual(manifest["artifactsSha256"], files)

    def make_boot_image(self, compiler_filter="verify"):
        images = self.inputs / "boot/arm64"
        images.mkdir(parents=True)
        for index, jar in enumerate(self.config["bootJars"]):
            name = "boot" if index == 0 else "boot-" + Path(jar).stem
            for ext in (".art", ".oat", ".vdex"):
                (images / (name + ext)).write_bytes(b"fixture")
        (self.inputs / "boot-image.json").write_text(json.dumps({
            "compilerFilter": compiler_filter, "dexLocationMode": "basename", "dex2oatSha256": "a" * 64,
        }))
        return images

    def test_pack_with_boot_image(self):
        self.make_boot_image()
        self.assemble()
        manifest = json.loads((self.pack / "manifest.json").read_text())
        self.assertEqual(manifest["bootImage"]["compilerFilter"], "verify")
        self.assertEqual(manifest["bootImage"]["dexLocationMode"], "basename")
        self.assertIn("-Ximage:boot/boot.art", manifest["extraVmArgs"])
        self.assertIn("-Xgc:SS", manifest["extraVmArgs"])
        self.assertNotIn(str(self.work), json.dumps(manifest))
        for path in (self.inputs / "boot/arm64").iterdir():
            rel = path.relative_to(self.inputs)
            self.assertEqual((self.pack / rel).read_bytes(), path.read_bytes())
            self.assertEqual(manifest["artifactsSha256"][rel.as_posix()],
                             hashlib.sha256(path.read_bytes()).hexdigest())

    def test_incomplete_boot_image(self):
        images = self.make_boot_image()
        (images / "boot-framework.vdex").unlink()
        with self.assertRaisesRegex(ValueError, "Incomplete Darwin boot image"):
            self.assemble()

    def test_missing_boot_image_metadata(self):
        self.make_boot_image()
        (self.inputs / "boot-image.json").unlink()
        with self.assertRaisesRegex(ValueError, "Incomplete Darwin boot image"):
            self.assemble()

    def test_reject_compiled_boot_image(self):
        self.make_boot_image("speed")
        with self.assertRaisesRegex(ValueError, "Unexpected Darwin boot image format"):
            self.assemble()

    def test_modified_trust_store(self):
        (self.trusted / "12345678.0").write_bytes(b"unexpected")
        with self.assertRaisesRegex(ValueError, "AOSP CA certificates"):
            self.assemble()
        self.assertFalse((self.pack / "manifest.json").exists())

    def test_missing_font(self):
        (self.inputs / "fonts/DroidSansFallback.ttf").unlink()
        with self.assertRaisesRegex(ValueError, "Missing input fonts/DroidSansFallback.ttf"):
            self.assemble()
        self.assertFalse((self.pack / "manifest.json").exists())

    def test_changed_font_map(self):
        (self.inputs / "fonts/font_fallback.xml").write_text("bad map")
        with self.assertRaisesRegex(ValueError, "Unexpected input fonts/font_fallback.xml"):
            self.assemble()

    def test_missing_resources(self):
        (self.inputs / "framework/framework-res.apk").unlink()
        with self.assertRaisesRegex(ValueError, "Missing framework-res"):
            self.assemble()
        self.assertFalse((self.pack / "manifest.json").exists())

    def test_incomplete_timezone_data(self):
        (self.inputs / "com.android.tzdata/etc/tz/versioned/10/icu/zoneinfo64.res").unlink()
        with self.assertRaisesRegex(ValueError, "Missing timezone"):
            self.assemble()
        self.assertFalse((self.pack / "manifest.json").exists())

    def test_changed_icu_input(self):
        (self.inputs / "com.android.i18n/etc/icu/icudt78l.dat").write_bytes(b"broken")
        with self.assertRaisesRegex(ValueError, "Unexpected input"):
            self.assemble()

    def test_different_source_manifest(self):
        (self.source / "inputs.json").write_text("{}")
        with self.assertRaisesRegex(ValueError, "manifest differ"):
            self.assemble()


if __name__ == "__main__":
    unittest.main()
