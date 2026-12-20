#!/usr/bin/env python3
"""Exercise libmediandk linkage, formats, DRM discovery and optional AVC round trip."""

import argparse
from pathlib import Path
import platform
import subprocess
import tempfile
import zipfile

from verify_app_component_factory import build_factory_apk
from verify_libdl import run_guest


PROBE = r"""
#include <dlfcn.h>
#include <jni.h>
#include <media/NdkMediaCrypto.h>
#include <media/NdkMediaDrm.h>

const char* probe_codec(void);

static const char* probe(void) {
    void* lib = dlopen("libmediandk.so", RTLD_NOW);
    if (!lib) return "dlopen";
    const char* names[] = {
        "AMediaCrypto_isCryptoSchemeSupported", "AMediaDrm_isCryptoSchemeSupported",
        "AMediaDrm_createByUUID", "AMediaDrm_release",
        "AMediaDrm_getPropertyString", "AMediaDrm_getPropertyByteArray",
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i)
        if (!dlsym(lib, names[i])) return names[i];
    if (dlclose(lib)) return "dlclose";

    const uint8_t uuid[16] = {0};
    if (AMediaCrypto_isCryptoSchemeSupported(uuid) ||
        AMediaDrm_isCryptoSchemeSupported(uuid, "video/mp4")) return "scheme";
    AMediaDrm *a = AMediaDrm_createByUUID(uuid);
    AMediaDrm *b = AMediaDrm_createByUUID(uuid);
    if (!a || !b || a == b) return "create";
    AMediaDrm_release(a);
    const char* initial = "unchanged";
    const char* value = initial;
    AMediaDrmByteArray bytes = {uuid, sizeof(uuid)};
    media_status_t s = AMediaDrm_getPropertyString(b, "vendor", &value);
    media_status_t t = AMediaDrm_getPropertyByteArray(b, "test", &bytes);
    AMediaDrm_release(b);
    if (s != AMEDIA_ERROR_INVALID_OBJECT || value != initial) return "string";
    if (t != AMEDIA_ERROR_INVALID_OBJECT || bytes.ptr != uuid ||
        bytes.length != sizeof(uuid)) return "bytes";
    return probe_codec();
}

JNIEXPORT jstring JNICALL
Java_dev_artlet_factorytest_MainActivity_nativeRunAbiFamiliesProbe(JNIEnv* env, jclass cls) {
    return (*env)->NewStringUTF(env, probe());
}
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for option in ("bin", "runtime-pack", "ndk"):
        parser.add_argument("--" + option, type=Path, required=True)
    parser.add_argument("--arm64", action="store_true")
    parser.add_argument("--avc", action="store_true", help="Require a working AVC encoder and decoder")
    args = parser.parse_args()
    mac = platform.system() == "Darwin"
    arm = args.arm64 or mac
    abi, target = ("arm64-v8a", "aarch64") if arm else ("x86_64", "x86_64")
    host = "darwin-x86_64" if mac else "linux-x86_64"
    cc = args.ndk / "toolchains/llvm/prebuilt" / host / "bin" / f"{target}-linux-android35-clang"
    with tempfile.TemporaryDirectory(prefix="artlet-media-drm-", dir="/tmp") as tmp:
        work = Path(tmp).resolve()
        apk = build_factory_apk(work, None, arm)
        so = work / "libabi_family_probe.so"
        subprocess.run([cc, "-O2", "-shared", "-fPIC", "-Wl,-z,max-page-size=16384",
                        Path(__file__).with_name("media_codec_probe.c"), f"-DTEST_AVC={int(args.avc)}",
                        "-x", "c", "-", "-lmediandk", "-ldl", "-o", so],
                       text=True, input=PROBE, check=True)
        with zipfile.ZipFile(apk, "a") as z:
            z.write(so, f"lib/{abi}/{so.name}")
        data = work / "data"
        data.mkdir()
        run_guest(args, work, apk, data, abi, expected="MEDIA_OK")
        print(f"PASS libmediandk {abi} API 35 symbols, formats and DRM"
              + (", AVC encode/decode" if args.avc else ""))


if __name__ == "__main__":
    main()
