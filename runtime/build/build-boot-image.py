#!/usr/bin/env python3
"""Build a local Linux runtime pack with a verified ART boot image."""

import argparse
import json
from pathlib import Path
import shutil
import tempfile

from boot_image import add_linux_image


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pack", type=Path, required=True, help="source Linux x86_64 pack")
    parser.add_argument("--dex2oat", type=Path, required=True, help="matching host dex2oat64")
    parser.add_argument("--output", type=Path, required=True, help="new output pack directory")
    parser.add_argument("--preloaded-classes", type=Path, help="optional AOSP preloaded-classes list")
    args = parser.parse_args()
    source = args.pack.resolve(strict=True)
    tool = args.dex2oat.resolve(strict=True)
    dest = args.output.resolve()
    if args.output.is_symlink() or dest.exists() or source in dest.parents:
        parser.error("choose a new directory outside the source pack")
    manifest = json.loads((source / "manifest.json").read_text(encoding="utf-8"))
    if (source / "manifest.json").is_symlink() or ":" in str(dest):
        parser.error("use a regular manifest file and a destination path without colons")
    with tempfile.TemporaryDirectory(dir=dest.parent, prefix=".artlet-boot-") as stage:
        pack = Path(stage) / "pack"
        shutil.copytree(source, pack, symlinks=True)
        try:
            add_linux_image(pack, manifest, tool, args.preloaded_classes)
        except ValueError as error:
            parser.error(str(error))
        (pack / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
        pack.rename(dest)


if __name__ == "__main__":
    main()
