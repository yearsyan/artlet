#!/usr/bin/env python3
"""Systematic Android Framework JNI coverage, clinit-bomb, parity, and APK-demand auditor.

Audits every `native` method declared in the Runtime Pack's bootclasspath JARs
(supporting DEX v35-v40 and Android 15+/17 DEX v41 multi-dex containers) against:
  1. Live Runtime `ARTLET_DUMP_JNI` RegisterNatives trace (exact method-level ground truth)
  2. Static Artlet C++ JNI registrations & `Java_*` exports in `src/runtime/*.cpp`
  3. Runtime Pack `manifest.json` (offline fallback when no live dump is supplied)
  4. Optional commercial APK DEX scans (`--apk`, repeatable) to rank missing Framework JNI
     classes by real-world app demand (direct calls, type references, and Class.forName strings)
  5. Optional Linux vs macOS live dump parity comparison (`--compare-dump`)
"""

import argparse
from collections import Counter, defaultdict
from dataclasses import dataclass, field
import json
from pathlib import Path
import re
import struct
import subprocess
import sys
import zipfile


REPO_ROOT = Path(__file__).resolve().parent.parent

# Standard Dalvik 16-bit code-unit widths for opcodes 0x00..0xFF (DEX format spec).
# Used to walk <clinit> bytecode accurately and detect invoke-static calls to native methods.
DALVIK_OP_WIDTHS: list[int] = [
    # 0x00..0x0F
    1, 1, 2, 3, 1, 2, 3, 1, 2, 3, 1, 1, 1, 1, 1, 1,
    # 0x10..0x1F
    1, 1, 1, 2, 3, 2, 2, 3, 5, 2, 2, 3, 2, 1, 1, 2,
    # 0x20..0x2F
    2, 1, 2, 2, 3, 3, 3, 1, 1, 2, 3, 3, 3, 2, 2, 2,
    # 0x30..0x3F
    2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 1, 1,
    # 0x40..0x4F
    1, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
    # 0x50..0x5F
    2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
    # 0x60..0x6F
    2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 3, 3,
    # 0x70..0x7F
    3, 3, 3, 1, 3, 3, 3, 3, 3, 1, 1, 1, 1, 1, 1, 1,
    # 0x80..0x8F
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    # 0x90..0x9F
    2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
    # 0xA0..0xAF
    2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
    # 0xB0..0xBF
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    # 0xC0..0xCF
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    # 0xD0..0xDF
    2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
    # 0xE0..0xEF
    2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
    # 0xF0..0xFF
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 4, 4, 3, 3, 2, 2,
]

CORE_JARS = {
    "core-oj-hostdex.jar",
    "core-libart-hostdex.jar",
    "core-icu4j-hostdex.jar",
    "bouncycastle-hostdex.jar",
    "conscrypt-hostdex.jar",
    "okhttp-hostdex.jar",
    "apache-xml-hostdex.jar",
}


@dataclass(frozen=True)
class NativeMethod:
    cls: str
    name: str
    sig: str
    is_static: bool
    jar: str


@dataclass
class ClassNativeInfo:
    cls: str
    jar: str
    methods: list[NativeMethod] = field(default_factory=list)
    clinit_calls_natives: set[tuple[str, str]] = field(default_factory=set)
    clinit_loads_libs: set[str] = field(default_factory=set)


def read_uleb128(buf: bytes, off: int) -> tuple[int, int]:
    res = 0
    shift = 0
    while True:
        b = buf[off]
        off += 1
        res |= (b & 0x7F) << shift
        if not (b & 0x80):
            return res, off
        shift += 7


def descriptor_to_dot(desc: str) -> str:
    if desc.startswith("L") and desc.endswith(";"):
        return desc[1:-1].replace("/", ".")
    return desc


def iter_dex_headers(data: bytes):
    """Yield (base_offset, file_size) for each DEX sub-file (handles DEX v41 containers)."""
    base = 0
    n = len(data)
    while base + 112 <= n and data[base : base + 4] == b"dex\n":
        file_size = struct.unpack_from("<I", data, base + 32)[0]
        if file_size < 112:
            break
        yield base, file_size
        base += file_size


def parse_dex_natives(data: bytes, jar_name: str, out: dict[str, ClassNativeInfo]) -> None:
    for base, _ in iter_dex_headers(data):
        (
            str_sz, str_off,
            type_sz, type_off,
            proto_sz, proto_off,
            _fld_sz, _fld_off,
            meth_sz, meth_off,
            cls_sz, cls_off,
        ) = struct.unpack_from("<12I", data, base + 56)

        str_cache: dict[int, str] = {}

        def get_str(idx: int) -> str:
            s = str_cache.get(idx)
            if s is not None:
                return s
            off = struct.unpack_from("<I", data, str_off + idx * 4)[0]
            _, off = read_uleb128(data, off)
            end = data.index(0, off)
            s = data[off:end].decode("utf-8", "replace")
            str_cache[idx] = s
            return s

        type_cache: dict[int, str] = {}

        def get_type(idx: int) -> str:
            t = type_cache.get(idx)
            if t is not None:
                return t
            t = get_str(struct.unpack_from("<I", data, type_off + idx * 4)[0])
            type_cache[idx] = t
            return t

        proto_cache: dict[int, str] = {}

        def get_proto(idx: int) -> str:
            p = proto_cache.get(idx)
            if p is not None:
                return p
            _shorty, ret, params_off = struct.unpack_from("<3I", data, proto_off + idx * 12)
            params = ""
            if params_off:
                cnt = struct.unpack_from("<I", data, params_off)[0]
                params = "".join(
                    get_type(struct.unpack_from("<H", data, params_off + 4 + j * 2)[0])
                    for j in range(cnt)
                )
            p = f"({params}){get_type(ret)}"
            proto_cache[idx] = p
            return p

        def get_method(mid: int) -> tuple[str, str, str]:
            c_idx, p_idx, n_idx = struct.unpack_from("<HHI", data, meth_off + mid * 8)
            return descriptor_to_dot(get_type(c_idx)), get_str(n_idx), get_proto(p_idx)

        for i in range(cls_sz):
            c_type, _acc, _sup, _ifaces, _src, _ann, cdata_off, _sval = struct.unpack_from(
                "<8I", data, cls_off + i * 32
            )
            if not cdata_off:
                continue
            off = cdata_off
            sf, off = read_uleb128(data, off)
            if_, off = read_uleb128(data, off)
            dm, off = read_uleb128(data, off)
            vm, off = read_uleb128(data, off)
            for _ in range(sf + if_):
                _, off = read_uleb128(data, off)
                _, off = read_uleb128(data, off)

            native_mids: dict[int, NativeMethod] = {}
            clinit_code_off = 0
            cls_dot = descriptor_to_dot(get_type(c_type))

            for count in (dm, vm):
                mid = 0
                for _ in range(count):
                    diff, off = read_uleb128(data, off)
                    m_acc, off = read_uleb128(data, off)
                    code_off, off = read_uleb128(data, off)
                    mid += diff
                    if m_acc & 0x0100:  # ACC_NATIVE
                        _mc, mname, msig = get_method(mid)
                        native_mids[mid] = NativeMethod(
                            cls=cls_dot,
                            name=mname,
                            sig=msig,
                            is_static=bool(m_acc & 0x0008),
                            jar=jar_name,
                        )
                    elif code_off and (m_acc & 0x10008) == 0x10008:  # ACC_CONSTRUCTOR | ACC_STATIC
                        _mc, mname, _msig = get_method(mid)
                        if mname == "<clinit>":
                            clinit_code_off = code_off

            if not native_mids:
                continue

            info = out.get(cls_dot)
            if info is None:
                info = ClassNativeInfo(cls=cls_dot, jar=jar_name)
                out[cls_dot] = info
            existing = {(m.name, m.sig) for m in info.methods}
            for nm in native_mids.values():
                if (nm.name, nm.sig) not in existing:
                    info.methods.append(nm)
                    existing.add((nm.name, nm.sig))

            # Walk <clinit> bytecode to find direct invoke-static calls into native methods
            # or System.loadLibrary("<name>").
            if clinit_code_off:
                insns_size = struct.unpack_from("<I", data, clinit_code_off + 12)[0]
                insns_start = clinit_code_off + 16
                pc = 0
                last_const_str: str | None = None
                while pc < insns_size:
                    unit = struct.unpack_from("<H", data, insns_start + pc * 2)[0]
                    op = unit & 0xFF
                    if unit in (0x0100, 0x0200, 0x0300):
                        break  # Data payload section at end of method
                    if op == 0x1A and pc + 1 < insns_size:  # const-string
                        sidx = struct.unpack_from("<H", data, insns_start + (pc + 1) * 2)[0]
                        if sidx < str_sz:
                            last_const_str = get_str(sidx)
                    elif op == 0x1B and pc + 2 < insns_size:  # const-string/jumbo
                        sidx = struct.unpack_from("<I", data, insns_start + (pc + 1) * 2)[0]
                        if sidx < str_sz:
                            last_const_str = get_str(sidx)
                    elif op in (0x71, 0x77) and pc + 2 < insns_size:  # invoke-static(/range)
                        called_mid = struct.unpack_from("<H", data, insns_start + (pc + 1) * 2)[0]
                        if called_mid in native_mids:
                            nm = native_mids[called_mid]
                            info.clinit_calls_natives.add((nm.name, nm.sig))
                        elif called_mid < meth_sz:
                            mc, mn, _ms = get_method(called_mid)
                            if mc == "java.lang.System" and mn == "loadLibrary" and last_const_str:
                                info.clinit_loads_libs.add(last_const_str)
                            elif mc == cls_dot and (mn, _ms) in existing:
                                info.clinit_calls_natives.add((mn, _ms))
                    pc += DALVIK_OP_WIDTHS[op]


def scan_bootclasspath(pack_dir: Path) -> tuple[dict[str, ClassNativeInfo], dict[str, ClassNativeInfo]]:
    fw_classes: dict[str, ClassNativeInfo] = {}
    core_classes: dict[str, ClassNativeInfo] = {}
    bcp_dir = pack_dir / "bootclasspath"
    for jar in sorted(bcp_dir.glob("*.jar")):
        target = core_classes if jar.name in CORE_JARS else fw_classes
        with zipfile.ZipFile(jar) as zf:
            for name in sorted(zf.namelist()):
                if name.endswith(".dex"):
                    parse_dex_natives(zf.read(name), jar.name, target)
    return fw_classes, core_classes


def decode_jni_java_export(sym: str) -> tuple[str, str] | None:
    """Decode `Java_pkg_Class_method` (short form) -> (dot_class, method_name)."""
    if not sym.startswith("Java_"):
        return None
    body = sym[5:]
    # Replace escaped sequences before stripping the `__<sig>` overload suffix so
    # leading-underscore methods (`Class__1method` -> `Class_\x01method`) survive.
    body = body.replace("_00024", "$").replace("_1", "\x01")
    if "__" in body:
        body = body.split("__", 1)[0]
    parts = body.split("_")
    if len(parts) < 2:
        return None
    method = parts[-1].replace("\x01", "_")
    cls = ".".join(p.replace("\x01", "_") for p in parts[:-1])
    return cls, method


def scan_static_artlet_jni(root: Path) -> tuple[set[tuple[str, str, str]], set[tuple[str, str]]]:
    """Scan Artlet C++ runtime files for RegisterNatives tables and JNIEXPORT Java_* functions.

    Returns:
      - exact_sigs: set of (dot_class, method_name, signature)
      - name_only: set of (dot_class, method_name) from Java_* exports (no sig)
    """
    exact_sigs: set[tuple[str, str, str]] = set()
    name_only: set[tuple[str, str]] = set()
    rt_dir = root / "src/runtime"
    if not rt_dir.is_dir():
        return exact_sigs, name_only

    for cpp in sorted(rt_dir.rglob("*.cpp")):
        txt = cpp.read_text(encoding="utf-8", errors="replace")
        # 1. JNIEXPORT ... Java_* exports (media_jni_stub.cpp, stats_jni_stub.cpp, etc.)
        for m in re.finditer(r"\bJNIEXPORT\b[^;{]*\b(Java_[A-Za-z0-9_]+)\s*\(", txt):
            dec = decode_jni_java_export(m.group(1))
            if dec:
                name_only.add(dec)

        # SoundPool registers on first use, after the startup trace has ended.
        if cpp.name == "soundpool_jni.cpp":
            for name, sig in re.findall(r'\bMETHOD\("(\w+)",\s*"(\([^"]*\)[A-Z])",', txt):
                exact_sigs.add(("android.media.SoundPool", name, sig))

        # Lazy connectivity JNI_OnLoad libraries.
        if cpp.name in ("connectivity_jni.cpp", "connectivity_t_jni.cpp"):
            classes = [
                m.group(1).replace("/", ".")
                for m in re.finditer(r'FindClass\(\s*"([a-zA-Z0-9_/$]+)"\s*\)', txt)
                if "/" in m.group(1) and not m.group(1).startswith("java/")
            ]
            # Associate each JNINativeMethod entry with the nearest preceding non-java FindClass
            for m in re.finditer(
                r'\{\s*"([A-Za-z0-9_$]+)"\s*,\s*"(\([^"]*\)[A-Za-z0-9_/;$\[]+)"\s*,',
                txt,
            ):
                mname, msig = m.group(1), m.group(2)
                # Find nearest FindClass before this position
                prefix = txt[: m.start()]
                fc = list(re.finditer(r'FindClass\(\s*"([a-zA-Z0-9_/$]+)"\s*\)', prefix))
                target_cls = None
                for hit in reversed(fc):
                    c = hit.group(1)
                    if c.startswith(("android/", "com/android/")):
                        target_cls = c.replace("/", ".")
                        break
                if target_cls:
                    exact_sigs.add((target_cls, mname, msig))
                elif len(classes) == 1:
                    exact_sigs.add((classes[0], mname, msig))

    return exact_sigs, name_only


def load_live_dump(path: Path) -> tuple[dict[tuple[str, str, str], str], set[str]]:
    """Read TSV produced by ARTLET_DUMP_JNI: phase\tclass\tmethod\tsig."""
    methods: dict[tuple[str, str, str], str] = {}
    classes: set[str] = set()
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        parts = line.split("\t")
        if len(parts) != 4:
            continue
        phase, cls, mname, msig = parts
        methods[(cls, mname, msig)] = phase
        classes.add(cls)
    return methods, classes


def scan_runtime_pack_uncalled_registers(pack_dir: Path) -> set[str]:
    """Check libandroid_runtime_artlet.so for compiled register_android_* symbols."""
    so = pack_dir / "lib64/libandroid_runtime_artlet.so"
    if not so.is_file():
        return set()
    try:
        out = subprocess.check_output(["nm", "-DC", str(so)], text=True, stderr=subprocess.DEVNULL)
    except Exception:
        return set()
    found: set[str] = set()
    for line in out.splitlines():
        m = re.search(r"\bT\s+(?:android::)?register_(android_[A-Za-z0-9_]+|com_android_[A-Za-z0-9_]+)\(", line)
        if m:
            found.add(m.group(1))
    return found


def scan_apk_framework_references(
    apk_path: Path, fw_class_set: set[str]
) -> tuple[set[str], set[tuple[str, str, str]], set[str]]:
    """Scan all DEXes in an APK for references to Framework classes, methods, and Class.forName strings."""
    ref_classes: set[str] = set()
    ref_methods: set[tuple[str, str, str]] = set()
    reflect_classes: set[str] = set()

    with zipfile.ZipFile(apk_path) as zf:
        dex_names = sorted(n for n in zf.namelist() if n.endswith(".dex"))
        for dname in dex_names:
            data = zf.read(dname)
            for base, _ in iter_dex_headers(data):
                (
                    str_sz, str_off,
                    type_sz, type_off,
                    proto_sz, proto_off,
                    _fld_sz, _fld_off,
                    meth_sz, meth_off,
                    _cls_sz, _cls_off,
                ) = struct.unpack_from("<12I", data, base + 56)

                str_cache: dict[int, str] = {}

                def get_str(idx: int) -> str:
                    s = str_cache.get(idx)
                    if s is not None:
                        return s
                    off = struct.unpack_from("<I", data, str_off + idx * 4)[0]
                    _, off = read_uleb128(data, off)
                    end = data.index(0, off)
                    s = data[off:end].decode("utf-8", "replace")
                    str_cache[idx] = s
                    return s

                def get_type(idx: int) -> str:
                    return get_str(struct.unpack_from("<I", data, type_off + idx * 4)[0])

                def get_proto(idx: int) -> str:
                    _shorty, ret, params_off = struct.unpack_from("<3I", data, proto_off + idx * 12)
                    params = ""
                    if params_off:
                        cnt = struct.unpack_from("<I", data, params_off)[0]
                        params = "".join(
                            get_type(struct.unpack_from("<H", data, params_off + 4 + j * 2)[0])
                            for j in range(cnt)
                        )
                    return f"({params}){get_type(ret)}"

                # 1. Direct type references
                fw_type_indices: dict[int, str] = {}
                for tid in range(type_sz):
                    td = get_type(tid)
                    if td.startswith(("Landroid/", "Lcom/android/")):
                        dot = descriptor_to_dot(td)
                        if dot in fw_class_set:
                            ref_classes.add(dot)
                            fw_type_indices[tid] = dot

                # 2. Direct method references into Framework classes with natives
                for mid in range(meth_sz):
                    c_idx, p_idx, n_idx = struct.unpack_from("<HHI", data, meth_off + mid * 8)
                    dot = fw_type_indices.get(c_idx)
                    if dot is not None:
                        ref_methods.add((dot, get_str(n_idx), get_proto(p_idx)))

                # 3. Reflection strings (e.g. Class.forName("android.media.ImageReader"))
                for sid in range(str_sz):
                    s = get_str(sid)
                    if s.startswith(("android.", "com.android.")) and s in fw_class_set:
                        reflect_classes.add(s)
                        ref_classes.add(s)

    return ref_classes, ref_methods, reflect_classes


def subsystem_of(cls: str) -> str:
    parts = cls.split(".")
    if cls.startswith("com.android.internal.") and len(parts) >= 4:
        return ".".join(parts[:4])
    if cls.startswith("com.android.") and len(parts) >= 3:
        return ".".join(parts[:3])
    if len(parts) >= 2:
        return ".".join(parts[:2])
    return parts[0]


def is_public_sdk_package(cls: str) -> bool:
    return cls.startswith("android.") and not cls.startswith("android.internal.")


def main() -> int:
    ap = argparse.ArgumentParser(description="Systematic Android Framework JNI Auditor for Artlet")
    ap.add_argument("--runtime-pack", required=True, help="Path to Artlet Runtime Pack directory")
    ap.add_argument("--dump", help="Live ARTLET_DUMP_JNI TSV file (exact RegisterNatives ground truth)")
    ap.add_argument("--compare-dump", help="Second ARTLET_DUMP_JNI TSV file (e.g. macOS vs Linux parity)")
    ap.add_argument("--apk", action="append", default=[], help="APK path to cross-reference (repeatable)")
    ap.add_argument("--subsystem", help="Show detailed class/method list for one subsystem (e.g. android.media)")
    ap.add_argument("--json", dest="json_out", help="Optional path to write machine-readable JSON report")
    args = ap.parse_args()

    pack_dir = Path(args.runtime_pack)
    manifest = json.loads((pack_dir / "manifest.json").read_text(encoding="utf-8"))
    fw_classes, core_classes = scan_bootclasspath(pack_dir)
    static_exact, static_name_only = scan_static_artlet_jni(REPO_ROOT)

    live_methods: dict[tuple[str, str, str], str] = {}
    live_classes: set[str] = set()
    using_live = False
    if args.dump:
        live_methods, live_classes = load_live_dump(Path(args.dump))
        using_live = True

    manifest_native_classes = set(manifest.get("coreNativeClasses", [])) | set(
        manifest.get("graphicsNativeClasses", [])
    )

    def method_status(m: NativeMethod) -> str:
        key = (m.cls, m.name, m.sig)
        if using_live:
            if key in live_methods:
                return f"live:{live_methods[key]}"
            if key in static_exact:
                return "static:lazy_jni"
            if (m.cls, m.name) in static_name_only:
                return "static:java_export"
            return "missing"
        # Offline fallback
        outer = m.cls.split("$", 1)[0]
        if outer in manifest_native_classes or m.cls in manifest_native_classes:
            return "manifest:pack_class"
        if key in static_exact:
            return "static:lazy_jni"
        if (m.cls, m.name) in static_name_only:
            return "static:java_export"
        return "missing"

    total_fw_methods = 0
    covered_fw_methods = 0
    source_counts: Counter[str] = Counter()
    subsys_total: Counter[str] = Counter()
    subsys_cov: Counter[str] = Counter()
    subsys_missing_cls: defaultdict[str, list[str]] = defaultdict(list)

    missing_by_class: dict[str, list[NativeMethod]] = {}
    partial_classes: dict[str, tuple[int, int, list[NativeMethod]]] = {}
    clinit_bombs: list[tuple[str, list[str], set[str]]] = []

    for cls, info in sorted(fw_classes.items()):
        sub = subsystem_of(cls)
        cov_here = 0
        miss_here: list[NativeMethod] = []
        miss_pairs: set[tuple[str, str]] = set()
        for m in info.methods:
            total_fw_methods += 1
            subsys_total[sub] += 1
            st = method_status(m)
            source_counts[st] += 1
            if st != "missing":
                covered_fw_methods += 1
                subsys_cov[sub] += 1
                cov_here += 1
            else:
                miss_here.append(m)
                miss_pairs.add((m.name, m.sig))
        if miss_here:
            missing_by_class[cls] = miss_here
            subsys_missing_cls[sub].append(cls)
            if cov_here > 0:
                partial_classes[cls] = (cov_here, len(info.methods), miss_here)
            bomb_calls = sorted(
                f"{n}{s}" for (n, s) in info.clinit_calls_natives if (n, s) in miss_pairs
            )
            if bomb_calls:
                clinit_bombs.append((cls, bomb_calls, info.clinit_loads_libs))

    mode_str = f"LIVE ({args.dump})" if using_live else "OFFLINE (manifest.json + static C++)"
    print(f"=== Android Framework JNI Audit [{mode_str}] ===")
    print(f"Runtime Pack           : {pack_dir} (API {manifest.get('androidApiLevel')}, {manifest.get('aospTag')})")
    print(f"Framework native class : {len(fw_classes)} classes ({len(fw_classes) - len(missing_by_class)} full, {len(partial_classes)} partial, {len(missing_by_class) - len(partial_classes)} uncovered)")
    pct = (100.0 * covered_fw_methods / total_fw_methods) if total_fw_methods else 0.0
    print(f"Framework native meths : {covered_fw_methods}/{total_fw_methods} ({pct:.1f}%) | missing={total_fw_methods - covered_fw_methods}")
    print(f"Core libcore jars      : {len(core_classes)} classes, {sum(len(c.methods) for c in core_classes.values())} native methods (bound by ART/libopenjdk/libjavacore/libicu/conscrypt)")
    print("Coverage breakdown     :", dict(sorted(source_counts.items())))

    # Check compiled-but-unregistered symbols inside libandroid_runtime_artlet.so
    compiled_regs = scan_runtime_pack_uncalled_registers(pack_dir)
    if using_live and compiled_regs:
        dormant = []
        for reg_sym in sorted(compiled_regs):
            # Convert register_android_media_ImageReader -> android.media.ImageReader
            tail = reg_sym.replace("_", ".")
            matched = [c for c in missing_by_class if c.replace("$", ".") == tail]
            if matched:
                dormant.append((reg_sym, matched[0], len(missing_by_class[matched[0]])))
        if dormant:
            print("\n=== Dormant JNI (compiled in libandroid_runtime_artlet.so but NOT registered at startup!) ===")
            for sym, cls, cnt in dormant:
                print(f"  {cls:48s} ({cnt:2d} missing methods) <- symbol `register_{sym}` already in .so!")

    print("\n=== Coverage by Framework Subsystem (sorted by missing methods) ===")
    rows = sorted(
        subsys_total.keys(),
        key=lambda s: (-(subsys_total[s] - subsys_cov[s]), s),
    )
    for sub in rows[:28]:
        tot = subsys_total[sub]
        cov = subsys_cov[sub]
        miss = tot - cov
        p = 100.0 * cov / tot if tot else 0.0
        print(f"  {sub:34s} {cov:4d}/{tot:4d} ({p:5.1f}%) | miss={miss:4d} ({len(subsys_missing_cls[sub]):3d} classes)")

    if partial_classes:
        print(f"\n=== Partially Covered Classes ({len(partial_classes)} classes — have SOME registered & SOME missing!) ===")
        for cls, (cov, tot, miss_list) in sorted(partial_classes.items(), key=lambda x: -len(x[1][2]))[:25]:
            sample = ", ".join(m.name for m in miss_list[:6])
            more = f" (+{len(miss_list)-6})" if len(miss_list) > 6 else ""
            print(f"  {cls:48s} {cov:3d}/{tot:3d} | missing: {sample}{more}")

    pub_bombs = [b for b in clinit_bombs if is_public_sdk_package(b[0])]
    int_bombs = [b for b in clinit_bombs if not is_public_sdk_package(b[0])]
    print(f"\n=== <clinit> Bombs (class crashes on first touch / Class.forName): {len(pub_bombs)} public SDK + {len(int_bombs)} internal ===")
    for cls, calls, libs in pub_bombs:
        lib_str = f" [loads {','.join(sorted(libs))}]" if libs else ""
        print(f"  {cls:50s} calls {', '.join(calls[:3])}{lib_str}")

    if args.subsystem:
        print(f"\n=== Subsystem Detail: {args.subsystem} ===")
        for cls in sorted(subsys_missing_cls.get(args.subsystem, [])):
            info = fw_classes[cls]
            miss = missing_by_class[cls]
            bomb = " [CLINIT-BOMB]" if any(b[0] == cls for b in clinit_bombs) else ""
            print(f"  {cls} ({len(miss)}/{len(info.methods)} missing){bomb}:")
            for m in miss:
                st = "static " if m.is_static else ""
                print(f"    {st}{m.name}{m.sig}")

    # Optional cross-platform live dump diff (Linux vs macOS)
    if args.compare_dump and using_live:
        other_methods, _ = load_live_dump(Path(args.compare_dump))
        a_set = set(live_methods.keys())
        b_set = set(other_methods.keys())
        a_only = sorted(a_set - b_set)
        b_only = sorted(b_set - a_set)
        print(f"\n=== Live JNI Parity Diff ({Path(args.dump).name} vs {Path(args.compare_dump).name}) ===")
        print(f"  Dump A total: {len(a_set)} | Dump B total: {len(b_set)} | A-only: {len(a_only)} | B-only: {len(b_only)}")
        a_by_cls: defaultdict[str, list[str]] = defaultdict(list)
        b_by_cls: defaultdict[str, list[str]] = defaultdict(list)
        for c, n, _ in a_only:
            a_by_cls[c].append(n)
        for c, n, _ in b_only:
            b_by_cls[c].append(n)
        if a_by_cls:
            print("  Only in Dump A (by class):")
            for c, ms in sorted(a_by_cls.items()):
                print(f"    {c:48s} ({len(ms):3d}): {', '.join(ms[:5])}{'...' if len(ms)>5 else ''}")
        if b_by_cls:
            print("  Only in Dump B (by class):")
            for c, ms in sorted(b_by_cls.items()):
                print(f"    {c:48s} ({len(ms):3d}): {', '.join(ms[:5])}{'...' if len(ms)>5 else ''}")

    # Commercial APK cross-reference
    apk_report = {}
    if args.apk:
        fw_class_set = set(fw_classes.keys())
        bomb_map = {cls: calls for cls, calls, _ in clinit_bombs}
        cls_hits: defaultdict[str, list[str]] = defaultdict(list)
        direct_native_hits: defaultdict[tuple[str, str, str], list[str]] = defaultdict(list)
        reflect_hits: defaultdict[str, list[str]] = defaultdict(list)

        for apk_str in args.apk:
            apk_p = Path(apk_str)
            r_cls, r_meth, r_refl = scan_apk_framework_references(apk_p, fw_class_set)
            for c in r_cls:
                if c in missing_by_class:
                    cls_hits[c].append(apk_p.name)
            for c in r_refl:
                if c in missing_by_class:
                    reflect_hits[c].append(apk_p.name)
            miss_meth_set = {
                (m.cls, m.name, m.sig)
                for ms in missing_by_class.values()
                for m in ms
            }
            for mk in r_meth:
                if mk in miss_meth_set:
                    direct_native_hits[mk].append(apk_p.name)

        print(f"\n=== Commercial APK Demand Matrix ({len(args.apk)} APKs) ===")
        print(f"APKs scanned: {', '.join(Path(a).name for a in args.apk)}")
        print(f"\n-- Direct Missing Native Method Calls ({len(direct_native_hits)} unique methods) --")
        for (c, n, s), apks in sorted(direct_native_hits.items(), key=lambda x: (-len(x[1]), x[0])):
            print(f"  [{len(apks)}/{len(args.apk)}] {c}.{n}{s}  ({', '.join(apks)})")

        print(f"\n-- Referenced Framework Classes With Missing Natives ({len(cls_hits)} classes, ranked by APK demand + clinit bomb) --")
        ranked = sorted(
            cls_hits.items(),
            key=lambda kv: (
                -len(kv[1]),
                0 if kv[0] in bomb_map else 1,
                0 if is_public_sdk_package(kv[0]) else 1,
                kv[0],
            ),
        )
        for cls, apks in ranked[:60]:
            miss = missing_by_class[cls]
            tot = len(fw_classes[cls].methods)
            tags = []
            if cls in bomb_map:
                tags.append("CLINIT-BOMB")
            if cls in reflect_hits:
                tags.append("Class.forName")
            if cls in partial_classes:
                tags.append(f"partial:{tot-len(miss)}/{tot}")
            tag_s = f" [{', '.join(tags)}]" if tags else ""
            sample = ", ".join(m.name for m in miss[:4])
            more = f" (+{len(miss)-4})" if len(miss) > 4 else ""
            print(f"  [{len(apks)}/{len(args.apk)}] {cls:46s} miss={len(miss):2d}/{tot:2d}{tag_s} | {sample}{more}")

        apk_report = {
            "apks": [Path(a).name for a in args.apk],
            "directMissingNativeCalls": [
                {"class": c, "method": n, "sig": s, "apks": apks}
                for (c, n, s), apks in sorted(direct_native_hits.items(), key=lambda x: (-len(x[1]), x[0]))
            ],
            "referencedMissingClasses": [
                {
                    "class": cls,
                    "apks": apks,
                    "missingCount": len(missing_by_class[cls]),
                    "totalNatives": len(fw_classes[cls].methods),
                    "clinitBomb": bomb_map.get(cls, []),
                    "viaReflection": cls in reflect_hits,
                    "missingMethods": [f"{m.name}{m.sig}" for m in missing_by_class[cls]],
                }
                for cls, apks in ranked
            ],
        }

    if args.json_out:
        payload = {
            "mode": mode_str,
            "apiLevel": manifest.get("androidApiLevel"),
            "totalFrameworkNativeClasses": len(fw_classes),
            "coveredFrameworkNativeMethods": covered_fw_methods,
            "totalFrameworkNativeMethods": total_fw_methods,
            "sourceCounts": dict(source_counts),
            "clinitBombsPublic": [
                {"class": c, "calls": calls, "libs": sorted(libs)} for c, calls, libs in pub_bombs
            ],
            "partialClasses": {
                c: {"covered": cov, "total": tot, "missing": [f"{m.name}{m.sig}" for m in ms]}
                for c, (cov, tot, ms) in partial_classes.items()
            },
            "apkDemand": apk_report,
        }
        Path(args.json_out).write_text(json.dumps(payload, indent=2), encoding="utf-8")
        print(f"\nWrote JSON report: {args.json_out}")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
