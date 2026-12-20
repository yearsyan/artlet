#!/usr/bin/env python3
"""Run NDK libdl checks in a guest APK on Linux native, Dynarmic or macOS Rewriter."""

import argparse
import json
from pathlib import Path
import platform
import shutil
import struct
import subprocess
import tempfile
import time
import zipfile

from verify_app_component_factory import MANIFEST_XML, build_factory_apk


def build(work, ndk, arm64, sdk):
    host = "darwin-x86_64" if platform.system() == "Darwin" else "linux-x86_64"
    target, abi = ("aarch64", "arm64-v8a") if arm64 else ("x86_64", "x86_64")
    tc = ndk / "toolchains/llvm/prebuilt" / host
    clang = tc / "bin" / f"{target}-linux-android35-clang"
    data = work / "data"
    data.mkdir()

    def symbols(path, kind):
        output = subprocess.check_output([tc / "bin/llvm-nm", "-D", "-j", kind, path], text=True)
        return {line.split("@")[0] for line in output.splitlines()}

    def compile_so(name, code, *args, directory=data):
        path = directory / name
        directory.mkdir(parents=True, exist_ok=True)
        subprocess.run([clang, "-O2", "-shared", "-fPIC", "-Wl,-z,max-page-size=16384",
                        f"-Wl,-soname,{name}", "-I", work, "-x", "c", "-", *args, "-ldl", "-o", path],
                       text=True, input=code, check=True)
        return path

    stub = tc / "sysroot/usr/lib" / f"{target}-linux-android/35/libdl.so"
    exports = symbols(stub, "--defined-only")
    assert len(exports) == 12, exports
    (work / "libdl_exports.inc").write_text("".join(f'"{s}",\n' for s in sorted(exports)))
    script = work / "symbols.map"
    script.write_text("V1 { global: transform; }; V2 { global: transform; local: *; } V1;\n")
    versions = compile_so("libversions.so", r"""
        int old(int n) { return n + 1; }
        int current(int n) { return n + 2; }
        __asm__(".symver old,transform@V1");
        __asm__(".symver current,transform@@V2");
    """, f"-Wl,--version-script={script}")
    # Relocations must observe the same global scope as dlsym(RTLD_DEFAULT).
    compile_so("libweak.so", """
        extern int transform(int) __attribute__((weak));
        int see_global(void) { return transform ? transform(5) : -1; }
    """)
    compile_so("libpeer.so", """
        #include <dlfcn.h>
        int probe_collision(void) { return 22; }
        int check_peer(void) {
            int (*self)(void) = dlsym(RTLD_DEFAULT, "probe_collision");
            if (dlsym(RTLD_DEFAULT, "probe_jni_only")) return -1;
            return self && self() == 22 ? probe_collision() : -2;
        }
    """, "-fsemantic-interposition")
    # Identical layout, different instructions at the same guest PC.
    for name, tag in (("libcycle.so", 10), ("libother.so", 20)):
        compile_so(name, r"""
            #include <dlfcn.h>
            #include <unistd.h>
            extern int __cxa_atexit(void (*)(void*), void*, void*);
            extern int __cxa_thread_atexit_impl(void (*)(void*), void*, void*);
            static int count, *log;
            static __thread int local = 7;
            static void record(void* p) { *log = *log * 10 + *(int*)p; }
            static int first = 1, second = 2, third = 3, fourth = 4;
            __attribute__((constructor)) static void init(void) { count = 1; }
            static void* next;
            void close_on_exit(void* h) { next = h; }
            __attribute__((destructor)) static void fini(void) {
                if (log) record(&third);
                if (next && dlclose(next) != 0) *log = -100;
            }
            void* worker(void* p) {
                int* flags = p;
                __atomic_store_n(&flags[0], 1, __ATOMIC_RELEASE);
                while (!__atomic_load_n(&flags[1], __ATOMIC_ACQUIRE)) usleep(1000);
                return p;
            }
            int touch(int* events) {
                if (!log) {
                    log = events;
                    if (__cxa_atexit(record, &first, &count) ||
                        __cxa_atexit(record, &second, &count)) return -1;
                }
                return TAG + count++ + local++;
            }
            int arm_tls(void) {
                return __cxa_thread_atexit_impl(record, &fourth, &count);
            }
        """, f"-DTAG={tag}")
    # Check that both slow paths enter the guest check with the right
    # arguments, in addition to the real compiler-generated checks below.
    compile_so("libguard.so", r"""
        #include <stdint.h>
        static unsigned hits;
        unsigned observed(void) { return hits; }
        __attribute__((aligned(4096))) void __cfi_check(uint64_t id, void* target, void* diag) {
            if (target != (void*)&observed || id != UINT64_C(0xabcdef0123456789))
                __builtin_trap();
            if (!diag) hits |= 1;
            else if (*(unsigned*)diag == 73) hits |= 2;
            else __builtin_trap();
        }
    """, "-Wl,-Bsymbolic")
    compile_so("libbadcheck.so", "int __cfi_check = 1;")
    cfi = ["-flto", "-fvisibility=hidden", "-fsanitize=cfi-icall", "-fsanitize-cfi-cross-dso"]
    public = '__attribute__((visibility("default"))) int '
    target_so = compile_so("libtarget.so", public + "increment(int n) { return n + 1; }", *cfi)
    assert "__cfi_check" in symbols(target_so, "--defined-only")
    call = public + "apply(int (*fn)(int), int n) { return fn(n); }"
    regular = compile_so("libcaller.so", call, *cfi)
    diag = compile_so("libdiagnostic.so", call, *cfi, "-fno-sanitize-trap=cfi-icall")
    ubsan = f"libclang_rt.ubsan_standalone-{target}-android.so"
    shutil.copyfile(next((tc / "lib/clang").glob(f"*/lib/linux/{ubsan}")), data / ubsan)
    assert "__cfi_slowpath" in symbols(regular, "--undefined-only")
    assert "__cfi_slowpath_diag" in symbols(diag, "--undefined-only")

    # Immutable bytes surrounded by process-specific relocations exercise
    # page-by-page RELRO comparison at two different load addresses.
    compile_so("libslotdep.so", r"""
        __attribute__((used, section(".data.rel.ro"), aligned(16384)))
        static const unsigned char payload[32768] = {17, 33, 91, 123};
        const unsigned char* dep_payload(void) { return payload; }
    """)
    compile_so("libslot.so", r"""
        extern const unsigned char* dep_payload(void);
        const unsigned char* slot_payload(void) { return dep_payload(); }
        int slot_value(void) { return dep_payload()[1]; }
    """, "-L", data, "-lslotdep")
    for directory, value in (("red", 11), ("blue", 22)):
        compile_so("libcolor.so", r"""
            #include <dlfcn.h>
            int color(void) { return VALUE; }
            int color_default(void) {
                int (*f)(void) = dlsym(RTLD_DEFAULT, "color");
                return f ? f() : -1;
            }
            int color_reopen(void) {
                void* h = dlopen("libcolor.so", RTLD_NOW);
                if (!h) return -1;
                int (*f)(void) = dlsym(h, "color");
                int result = f ? f() : -2;
                dlclose(h);
                return result;
            }
        """, f"-DVALUE={value}", directory=data / directory)
    compile_so("libpaint.so", """
        extern int color(void);
        int paint(void) { return color() + 1; }
    """, "-L", data / "red", "-lcolor", directory=data / "consumer")

    manifest = MANIFEST_XML.replace('targetSdkVersion="35"', f'targetSdkVersion="{sdk}"')
    apk = build_factory_apk(work, None, arm64, manifest=manifest)
    with zipfile.ZipFile(apk, "a") as z:
        entry = zipfile.ZipInfo("assets/versions.bin")
        start = z.start_dir + 30 + len(entry.filename) + 4
        pad = -start % 16384
        entry.extra = struct.pack("<HH", 0xCAFE, pad) + bytes(pad)
        z.writestr(entry, versions.read_bytes())
        versions.unlink()  # the only copy must be loaded from the APK by descriptor
        source = Path(__file__).with_name("libdl_probe.c").read_text()
        probe = compile_so("libabi_family_probe.so", source,
                           f"-DMEMBER_OFFSET={start + pad}", f"-DEXPECTED_SDK={sdk}")
        z.write(probe, f"lib/{abi}/{probe.name}")
    return apk, data, abi


def verify_bridge(binary, pack, apk, data, abi):
    """Check the namespace callbacks ART uses, independent of guest dlsym."""
    import ctypes as c

    suffix = "dylib" if platform.system() == "Darwin" else "so"
    library = binary.resolve().with_name("libartlet_nb." + suffix)
    bridge = c.CDLL(str(library))
    ptr, string = c.c_void_p, c.c_char_p
    configure = bridge.artlet_nb_configure_opaque
    configure.argtypes = (c.c_uint32, c.c_uint32, string, string)
    configure.restype = ptr
    assert configure(10001, 37, str(pack.resolve() / "lib64").encode(),
                     f"{apk}!/lib/{abi}".encode())
    # NativeBridgeCallbacks v9 starts with one padded version word.
    table = (ptr * 22).in_dll(bridge, "NativeBridgeItf")
    assert table[0] == 9
    create = c.CFUNCTYPE(ptr, string, string, string, c.c_uint64, string, ptr)(table[12])
    link = c.CFUNCTYPE(c.c_bool, ptr, ptr, string)(table[13])
    load = c.CFUNCTYPE(ptr, string, c.c_int, ptr)(table[14])
    vendor = c.CFUNCTYPE(ptr)(table[15])
    exported = c.CFUNCTYPE(ptr, string)(table[16])
    close = c.CFUNCTYPE(c.c_int, ptr)(table[8])
    parent = exported(b"default")
    assert parent and not exported(b"nonexistent")
    assert vendor() and vendor() == exported(b"sphal") != parent
    assert not load(str(data / "red/libcolor.so").encode(), 2, vendor())
    red = create(b"red", str(data / "red").encode(), None, 1, None, parent)
    blue = create(b"blue", str(data / "blue").encode(), None, 1, None, parent)
    child = create(b"child", str(data / "consumer").encode(), None, 1, None, parent)
    assert red and blue and child and red != blue
    a, b = load(b"libcolor.so", 2, red), load(b"libcolor.so", 2, blue)
    assert a and b and a != b
    assert not load(b"libcolor.so", 2, child)
    assert not load(b"libcolor.so", 2, 123)
    assert link(child, red, b"libcolor.so")
    shared = load(b"libcolor.so", 2, child)
    assert shared == a
    assert all(close(h) == 0 for h in (shared, a, b))
    print(f"PASS NativeBridge v9 {abi} namespace callbacks")


def run_guest(args, work, apk, data, abi, *, expected="LIBDL_OK", env=None):
    # The same probes run with flat data directories and with the app/ container
    # layout. Stage inputs only once so a second launch reuses the real RELRO file.
    app = data / "app"
    if not app.exists():
        inputs = list(data.iterdir())
        app.mkdir()
        for item in inputs:
            copy = shutil.copytree if item.is_dir() else shutil.copyfile
            copy(item, app / item.name)
    reports = [root / "files/factory_report.json" for root in (app, data)]
    for report in reports:
        report.unlink(missing_ok=True)
    with (work / "output").open("w+") as log:
        proc = subprocess.Popen([args.bin, "--headless", "--apk", apk, "--data-dir", data,
                                 "--runtime-pack", args.runtime_pack], env=env, stdout=log, stderr=subprocess.STDOUT)
        result = None
        try:
            deadline = time.monotonic() + 35
            while proc.poll() is None and time.monotonic() < deadline:
                report = next((p for p in reports if p.is_file()), None)
                if report and (data / "artlet.sock").exists():
                    try:
                        result = json.loads(report.read_text())["ndkResult"]
                        break
                    except (json.JSONDecodeError, KeyError):
                        pass
                time.sleep(0.05)
        finally:
            if proc.poll() is None:
                try:
                    subprocess.run([args.bin, "ctl", "--data-dir", data, "stop"],
                                   capture_output=True, timeout=10)
                    proc.wait(timeout=15)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
        if proc.returncode or result != expected:
            log.seek(0)
            raise AssertionError(f"{abi} result={result} rc={proc.returncode}\n{log.read()[-3500:]}")
        return report.parent.parent


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("bin", "runtime-pack", "ndk"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--arm64", action="store_true")
    parser.add_argument("--target-sdk", type=int, default=32)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="artlet-dl-", dir="/tmp") as temp:
        work = Path(temp).resolve()
        apk, data, abi = build(work, args.ndk.resolve(), args.arm64 or platform.system() == "Darwin",
                               args.target_sdk)
        verify_bridge(args.bin, args.runtime_pack, apk, data, abi)
        app = run_guest(args, work, apk, data, abi)
        relro = app / "slot.relro"
        before = relro.stat()
        assert before.st_size >= 32768
        second_app = run_guest(args, work, apk, data, abi)
        assert second_app == app
        after = relro.stat()
        assert (before.st_ino, before.st_size, before.st_mtime_ns) == (
            after.st_ino, after.st_size, after.st_mtime_ns)
        print(f"PASS libdl {abi} 12/12 targetSdk={args.target_sdk}, fd+offset, versions, handles, "
              "CFI, recursive reservations, cross-process RELRO, namespaces, "
              "physical unload, finalizers, TLS, same-address code replacement")


if __name__ == "__main__":
    main()
