# SPDX-License-Identifier: Apache-2.0
"""Build verify-only boot images with the Linux host dex2oat for both runtime packs."""

import hashlib
import os
from pathlib import Path
import subprocess

DEX2OAT = "prebuilts/module_sdk/art/current/host-exports/x86_64/bin/dex2oat64"
BASENAME_PATCH = "art/0001-host-boot-image-basenames.patch"


def digest(path):
    sha = hashlib.sha256()
    with path.open("rb") as source:
        for block in iter(lambda: source.read(1 << 20), b""):
            sha.update(block)
    return sha.hexdigest()


def build_image(pack, bcp, tool, output, isa, preloaded_classes=None):
    """Use actual files for compilation and only their ordered basenames for ART locations."""
    if not tool.is_file():
        raise FileNotFoundError(
            f"Missing matching host dex2oat64 at {tool}. Use --no-boot-image for a plain pack.")
    pack = pack.resolve(strict=True)
    tool = tool.resolve(strict=True)
    jars = [Path(name) for name in bcp]
    if not jars or len({jar.stem for jar in jars}) != len(jars):
        raise ValueError("Expected distinct boot JAR names")
    for jar in jars:
        if (jar.is_absolute() or ".." in jar.parts or ":" in jar.name or
                jar.suffix != ".jar" or not (pack / jar).is_file()):
            raise ValueError(f"Invalid boot class path entry {jar}")

    images = output / isa
    images.mkdir()
    cmd = [tool, "--host", "--instruction-set=" + isa, "--base=0x70000000"]
    if isa == "arm64":
        # CMC selects the non-read-barrier image layout. Darwin itself keeps SemiSpace.
        cmd.extend(["--runtime-arg", "-Xgc:CMC"])
    cmd.extend(["--compiler-filter=verify", "--force-determinism", "--avoid-storing-invocation",
                "--android-root=" + str(pack), f"--image={isa}/boot.art",
                f"--oat-file={isa}/boot.oat", "-j4"])
    if preloaded_classes:
        preloaded_classes = preloaded_classes.resolve(strict=True)
        cmd.append("--preloaded-classes=" + str(preloaded_classes))
    for jar in jars:
        cmd.extend(["--dex-file=" + str(pack / jar), "--dex-location=" + jar.name])
    subprocess.run(cmd, cwd=output, check=True,
                   env=dict(os.environ, ANDROID_ROOT=str(pack), ANDROID_ART_ROOT=str(pack)))
    bases = ["boot"] + ["boot-" + jar.stem for jar in jars[1:]]
    for base in bases:
        for ext in (".art", ".oat", ".vdex"):
            path = images / (base + ext)
            if not path.is_file() or not path.stat().st_size:
                raise RuntimeError(f"Missing or empty boot image artifact {path}")
    info = {"compilerFilter": "verify", "dexLocationMode": "basename", "dex2oatSha256": digest(tool)}
    if preloaded_classes:
        info["preloadedClassesSha256"] = digest(preloaded_classes)
    return info


def add_linux_image(pack, manifest, tool, preloaded_classes=None):
    """Complete the private staging pack before manifest publication or atomic exchange."""
    if manifest["hostAbi"] != "linux-x86_64":
        raise ValueError("Expected a Linux x86_64 pack")
    if not any(p["id"] == BASENAME_PATCH and p.get("status") == "verified_applied"
               for p in manifest.get("appliedPatches", ())):
        raise ValueError("Rebuild Host ART with the boot image basename patch first")
    options = manifest.setdefault("extraVmArgs", [])
    if any(arg.startswith("-Ximage:") for arg in options):
        raise ValueError("Expected an input pack without a boot image")
    output = pack / "boot"
    output.mkdir()
    manifest["bootImage"] = build_image(pack, manifest["bootclasspath"], tool, output,
                                         "x86_64", preloaded_classes)
    hashes = manifest.setdefault("artifactsSha256", {})
    for path in sorted((output / "x86_64").iterdir()):
        hashes[path.relative_to(pack).as_posix()] = digest(path)
    options.append("-Ximage:boot/boot.art")
