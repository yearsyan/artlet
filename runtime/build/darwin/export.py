#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Export the pinned source subset and Soong-generated data from a Linux checkout."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from boot_image import DEX2OAT, build_image, digest

CONFIG = Path(__file__).resolve().parents[2] / "manifests/android-17.0.0_r2-darwin-arm64.json"
NOTICES = {"NOTICE", "COPYING", "LICENSE", "LICENSE.txt", "LICENSE.md",
           "LICENSE.TXT", "README.ijg", "FTL.TXT", "PATENTS"}


def export_project(out, tree, project, config):
    git = ["git", "-C", tree / project]
    rev = config["revision"]
    paths = config["paths"]
    # Include any top-level notices present in this pinned revision.
    if paths:
        names = subprocess.check_output(git + ["ls-tree", "--name-only", rev], text=True)
        paths = paths + sorted(NOTICES.intersection(names.splitlines()))
    with subprocess.Popen(git + ["archive", rev] + paths, stdout=subprocess.PIPE) as src:
        with tarfile.open(fileobj=src.stdout, mode="r|") as files:
            for member in files:
                if not member.isfile():
                    continue
                if project == "external/boringssl" and member.name.endswith(
                        ("_test.cc", ".json", ".pem", ".der", ".acvp")):
                    continue
                data = files.extractfile(member)
                member.name = "aosp/" + project + "/" + member.name
                out.addfile(member, data)
        if src.wait():
            raise RuntimeError("git archive failed for " + project)


def export_input_headers(out, tree):
    intermediates = tree / "out/soong/.intermediates"
    constants = intermediates / "frameworks/native/libs/input/inputconstants-cpp-source/gen/include"
    for name in ("FocusDirection", "IInputConstants", "MotionEventFlag", "PointerCaptureMode",
                 "PointerIconType"):
        rel = "android/os/" + name + ".h"
        out.add(constants / rel, "gen/input/" + rel)
    labels = intermediates / "system/core/toolbox/toolbox_input_labels/gen/input.h-labels.h"
    out.add(labels, "gen/input/input.h-labels.h")


def export_generated(out, tree):
    export_input_headers(out, tree)
    base = tree / "out/soong/.intermediates/frameworks/base"
    # No device-side flag service on Darwin. Use Soong's selected values.
    for module, package in (("com.android.text.flags-aconfig", "com.android.text.flags"),
                            ("libs/hwui/hwui_flags", "com.android.graphics.hwui.flags"),
                            ("../native/libs/gui/libgui_flags", "com.android.graphics.libgui.flags")):
        name = package.replace(".", "_")
        with tempfile.TemporaryDirectory() as tmp:
            cache = base / module / (Path(module).name + ".aconfig.pb")
            subprocess.run([tree / "out/host/linux-x86/bin/aconfig", "create-cpp-lib",
                            "--cache", cache, "--out", tmp, "--mode", "force-read-only",
                            "--package", package], check=True)
            for path in (Path(tmp) / "include" / (name + ".h"), Path(tmp) / (name + ".cc")):
                out.add(path, "gen/" + path.name)
    res = (tree / "out/soong/.intermediates/frameworks/base" /
           "android.content.res.flags-aconfig-cc-host-ro/linux_glibc_x86_64_static/gen")
    for path in (res / "include/android_content_res.h", res / "android_content_res.cc"):
        out.add(path, "gen/" + path.name)
    art = tree / "out/soong/.intermediates/art"
    flags = art / "build/flags"
    header = flags / "art-aconfig-flags-lib/linux_glibc_x86_64_shared/gen/include/com_android_art_flags.h"
    out.add(header, "gen/" + header.name)
    with tempfile.TemporaryDirectory() as tmp:
        subprocess.run([tree / "out/host/linux-x86/bin/aconfig", "create-cpp-lib",
                        "--cache", flags / "art-aconfig-rw-flags/art-aconfig-rw-flags.aconfig.pb",
                        "--out", tmp, "--mode", "force-read-only",
                        "--package", "com.android.art.rw.flags"], check=True)
        for name in ("include/com_android_art_rw_flags.h", "com_android_art_rw_flags.cc"):
            path = Path(tmp) / name
            out.add(path, "gen/" + path.name)
    operators = sorted(art.glob("*/*operator_srcs/gen/gensrcs/art/**/*.operator_out.cc"))
    if not operators:
        raise RuntimeError("No generated ART operators. Build the Linux host runtime first.")
    for path in operators:
        out.add(path, "gen/" + str(path).split("/gensrcs/art/")[1])


def export_boot_image(out, tree, pack, jars, stage):
    """Cross-build the boot class path only. Darwin supplies all executable stubs."""
    info = build_image(pack, ["bootclasspath/" + jar for jar in jars],
                       tree / DEX2OAT, stage, "arm64")
    metadata = stage / "boot-image.json"
    metadata.write_text(json.dumps(info) + "\n")
    out.add(metadata, "input/boot-image.json")
    out.add(stage / "arm64", "input/boot/arm64")


def argument_parser():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tree", type=Path, help="built Android 17 r2 AOSP checkout")
    parser.add_argument("pack", type=Path, help="assembled API 37 Linux runtime pack")
    parser.add_argument("output", type=Path, help="new .tar.gz file")
    parser.add_argument("--boot-image", action=argparse.BooleanOptionalAction, default=True,
                        help="include a relocatable arm64 verify-only ART boot image by default")
    return parser


def main():
    parser = argument_parser()
    args = parser.parse_args()
    os.environ.update(GIT_OPTIONAL_LOCKS="0", GIT_NO_LAZY_FETCH="1")
    config = json.loads(CONFIG.read_text())
    manifest = json.loads((args.pack / "manifest.json").read_text())
    if any(config[k] != manifest[k] for k in ("aospTag", "androidApiLevel")):
        parser.error("wrong Runtime Pack baseline")
    for name in ("art", "libcore", "frameworks/base"):
        if manifest["aospRevisions"][name] != config["projects"][name]["revision"]:
            parser.error("wrong revision for " + name)
    # Stock AssetManager reads /system/framework. Require the pack-relative
    # resource override already built into Artlet's framework.jar.
    if not any(patch["id"] == "frameworks-base/0004-assetmanager-host-framework-res.patch"
               for patch in manifest.get("appliedPatches", ())):
        parser.error("framework.jar needs the Artlet host framework-res path patch")
    data = ["bootclasspath/" + jar for jar in config["bootJars"]]
    data.append("framework/framework-res.apk")
    data.append("etc/compatconfig/bootclasspath.xml")
    data.extend(config["dataSha256"])
    expected = {**manifest["artifactsSha256"], **config["dataSha256"]}
    for name in data:
        if expected.get(name) != digest(args.pack / name):
            parser.error("invalid Linux Runtime Pack input " + name)
    with tempfile.TemporaryDirectory(dir=args.output.parent) as tmp:
        archive = Path(tmp) / "inputs.tar.gz"
        with tarfile.open(archive, "w:gz", compresslevel=2, dereference=True) as out:
            out.add(CONFIG, "inputs.json")
            for name, project in config["projects"].items():
                export_project(out, args.tree, name, project)
            export_generated(out, args.tree)
            for name in data:
                out.add(args.pack / name, "input/" + name.removeprefix("bootclasspath/"))
            if args.boot_image:
                export_boot_image(out, args.tree, args.pack, config["bootJars"], Path(tmp))
        checksum = digest(archive)
        # Publish after all inputs have been verified. Never overwrite a previous export.
        os.link(archive, args.output)
        args.output.with_name(args.output.name + ".sha256").write_text(
            checksum + "  " + args.output.name + "\n")
    print(checksum, args.output)


if __name__ == "__main__":
    main()
