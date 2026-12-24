#!/usr/bin/env python3
"""Systematic NDK/Bionic ARM64 ABI coverage and parity auditor for Artlet.

Audits symbol coverage across:
  - Shared ARM64 ABI/NDK headers & implementations (src/guest/abi/, src/guest/ndk/)
  - Linux ARM64 Dynarmic (src/guest/translate/abi_bindings.cpp)
  - macOS ARM64 Rewriter (src/guest/rewriter/*.cpp)

Supports:
  1. Cross-backend parity summary (Dynarmic vs macOS Rewriter)
  2. Official Android NDK sysroot library family coverage (--ndk <path>)
  3. APK arm64-v8a imports by API family, with executable helpers reported separately
"""

import argparse
from collections import Counter, defaultdict
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile


REPO_ROOT = Path(__file__).resolve().parent.parent


def registration_source(path: Path) -> str:
    # Macro declarations such as STREAM(name) and M_DF1(name) are not
    # registrations of "name", "namef" or "namel".
    text = path.read_text(encoding="utf-8", errors="replace").replace("\\\n", "")
    return re.sub(r"(?m)^[ \t]*#define\b.*$", "", text)


def fallback_symbols(root: Path) -> dict[str, str]:
    """Read the same per-name policy table as the guest registration code."""
    tiers = {
        "Denied": "RESTRICTED", "Unsupported": "ENOSYS", "Spawn": "ENOSYS",
        "Default": "STUB_DEFAULT", "NoOp": "NO_OP",
    }
    result = {}
    for header in ("guest_process.hpp", "arm64_libc_ext.hpp"):
        source = registration_source(root / "src/guest/abi" / header)
        for action, name in re.findall(r"^\s*BIONIC_FALLBACK\((\w+),\s*(\w+)\);", source, re.M):
            if name in result:
                raise ValueError(f"duplicate fallback for {name}")
            result[name] = tiers[action]
    return result


def libc_status(root: Path, exports: set[str], registered: set[str], darwin: bool) -> dict[str, str]:
    # Only assign a functional tier to reviewed interfaces. A regex match
    # alone cannot establish working semantics, even for a direct alias.
    reviewed = fallback_symbols(root)
    for tier, names in {
        "IMPLEMENTED": """
            getpid getppid getpgid getpgrp getsid setpgid setpgrp setsid
            getpt posix_openpt unlockpt grantpt ptsname ptsname_r openpty
            tcgetpgrp tcsetpgrp tcgetsid sem_open sem_close sem_unlink
        """,
        "PARTIAL": """
            login_tty wait waitpid waitid wait4 kill killpg ttyname ttyname_r
            backtrace backtrace_symbols backtrace_symbols_fd
            __res_ninit __res_nclose __res_nquery __res_nsearch __res_nquerydomain
        """,
        "RESTRICTED": "process_madvise initgroups setgroups clone",
    }.items():
        reviewed.update(dict.fromkeys(names.split(), tier))
    reviewed.update(dict.fromkeys(("splice", "tee", "vmsplice"), "PARTIAL" if darwin else "IMPLEMENTED"))
    return {s: reviewed.get(s, "UNREVIEWED") if s in registered else "MISSING" for s in sorted(exports)}


def extract_shared_abi_symbols(root: Path) -> set[str]:
    syms: set[str] = set()

    syms.update(fallback_symbols(root))

    vk_commands = registration_source(root / "src/guest/ndk/vulkan_commands.inc")
    syms.update(re.findall(r"^ARTLET_VK\(\w+,\s*\w+,\s*(vk\w+)\)", vk_commands, re.M))
    for name in re.findall(r"^ARTLET_VK_PROMOTED\(\w+,\s*\w+,\s*(vk\w+),", vk_commands, re.M):
        syms.update((name, name + "KHR"))

    # 1. arm64_zlib.hpp (STREAM, DIRECT, add("..."))
    zlib_txt = registration_source(root / "src/guest/abi/arm64_zlib.hpp")
    for m in re.finditer(r"\b(?:STREAM|DIRECT)\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)", zlib_txt):
        syms.add(m.group(1))
    for m in re.finditer(r'\badd\(\s*"([^"]+)"', zlib_txt):
        syms.add(m.group(1))

    # 2. arm64_libm.hpp (M_D1, M_F1, M_DF1, M_D2, M_F2, M_DF2, M_LD1, M_LD2, C_REAL1, C_UNARY, reg/bind/data)
    libm_txt = registration_source(root / "src/guest/abi/arm64_libm.hpp")
    for m in re.finditer(r"\bM_DF[12]\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)", libm_txt):
        syms.add(m.group(1))
        syms.add(m.group(1) + "f")
    for m in re.finditer(r"\bM_D[12]\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)", libm_txt):
        syms.add(m.group(1))
    for m in re.finditer(r"\bM_F[12]\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)", libm_txt):
        syms.add(m.group(1) + "f")
    for m in re.finditer(r"\bM_LD[12]\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*,", libm_txt):
        syms.add(m.group(1) + "l")
    for m in re.finditer(r"\b(?:C_REAL1|C_UNARY)\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*,", libm_txt):
        syms.add(m.group(1))
        syms.add(m.group(1) + "f")
        syms.add(m.group(1) + "l")
    for m in re.finditer(r'\b(?:reg|bind|data)\(\s*"([^"]+)"', libm_txt):
        syms.add(m.group(1))

    # 3. arm64_signal.hpp (reg("a", "b", ...))
    sig_txt = (root / "src/guest/abi/arm64_signal.hpp").read_text(encoding="utf-8", errors="replace")
    for m in re.finditer(r'\breg\(\s*"([^"]+)"\s*,\s*"([^"]+)"', sig_txt):
        syms.add(m.group(1))
        syms.add(m.group(2))

    # 4. arm64_libc.hpp + arm64_libc_ext.hpp + arm64_c11_threads.hpp + arm64_log.hpp +
    #    guest_process.hpp + NDK registrations
    shared_files = [
        root / "src/guest/abi/arm64_libc.hpp",
        root / "src/guest/abi/arm64_libc_ext.hpp",
        root / "src/guest/abi/arm64_c11_threads.hpp",
        root / "src/guest/abi/arm64_log.hpp",
        root / "src/guest/abi/guest_process.hpp",
        root / "src/guest/abi/bionic_system.hpp",
        root / "src/guest/abi/bionic_accounts.hpp",
        root / "src/guest/abi/bionic_files.hpp",
        root / "src/guest/abi/bionic_iconv.hpp",
        root / "src/guest/abi/bionic_walk.hpp",
        root / "src/guest/abi/bionic_timer.hpp",
        root / "src/guest/abi/bionic_callbacks.hpp",
        root / "src/guest/abi/bionic_getopt.hpp",
        root / "src/guest/abi/bionic_diagnostics.cpp",
        root / "src/guest/abi/bionic_terminal.cpp",
        root / "src/guest/abi/bionic_session.cpp",
        root / "src/guest/abi/bionic_timezone.cpp",
        root / "src/guest/abi/bionic_trace.hpp",
        root / "src/guest/abi/bionic_stdio.hpp",
        root / "src/guest/abi/arm64_stdio.hpp",
        root / "src/guest/abi/bionic_netdb.cpp",
        root / "src/guest/abi/bionic_hosts.cpp",
        root / "src/guest/abi/bionic_dns.cpp",
        root / "src/guest/abi/bionic_resolver.cpp",
        root / "src/guest/abi/bionic_pipe.cpp",
        root / "src/guest/abi/bionic_sem.cpp",
        *sorted((root / "src/guest/ndk").glob("*.cpp")),
    ]
    for p in shared_files:
        txt = p.read_text(encoding="utf-8", errors="replace")
        for m in re.finditer(r'\b(?:reg|add|data|add_fn|add_obj)\(\s*"([^"]+)"', txt):
            syms.add(m.group(1))
        for m in re.finditer(r'for\s*\(\s*auto\s+\w+\s*:\s*\{([^}]+)\}\s*\)', txt):
            for sm in re.finditer(r'"([A-Za-z_][A-Za-z0-9_]*)"', m.group(1)):
                syms.add(sm.group(1))
        for m in re.finditer(r'\{\s*"((?:ANative|AAsset|AAudio|ASensor|ALooper|AndroidBitmap|ASharedMemory|AMEDIAFORMAT_KEY_|SL_|slCreate|egl|gl)[A-Za-z0-9_]*)"', txt):
            syms.add(m.group(1))

    return syms


def extract_dynarmic_symbols(root: Path, shared: set[str]) -> set[str]:
    syms = set(shared)
    for rel in (
        "src/guest/translate/abi_bindings.cpp",
        "src/guest/abi/bionic_regex.hpp",
    ):
        p = root / rel
        if not p.is_file():
            continue
        txt = p.read_text(encoding="utf-8", errors="replace")
        for m in re.finditer(r'\b(?:add_c|add_func|add_obj|add|reg)\(\s*"([^"]+)"', txt):
            syms.add(m.group(1))
        for m in re.finditer(r'\b(?:add_c|add_func)\(\s*[A-Za-z_][A-Za-z0-9_]*\s*\?\s*"([^"]+)"\s*:\s*"([^"]+)"', txt):
            syms.add(m.group(1))
            syms.add(m.group(2))
        for m in re.finditer(r'for\s*\(\s*auto\s+name\s*:\s*\{([^}]+)\}\s*\)', txt):
            for sm in re.finditer(r'"([A-Za-z_][A-Za-z0-9_]*)"', m.group(1)):
                syms.add(sm.group(1))
    return syms


def extract_macos_rewriter_symbols(root: Path, shared: set[str]) -> set[str]:
    syms = set(shared)
    for rel in (
        "src/guest/rewriter/loader.cpp",
        "src/guest/rewriter/imports.cpp",
        "src/guest/rewriter/platform.cpp",
        "src/guest/rewriter/threads.cpp",
        "src/guest/rewriter/io.cpp",
        "src/guest/rewriter/net.cpp",
    ):
        p = root / rel
        if not p.is_file():
            continue
        txt = p.read_text(encoding="utf-8", errors="replace")
        for m in re.finditer(r'\b(?:bind|bind_fn|host|rw|add|data)\(\s*"([^"]+)"', txt):
            syms.add(m.group(1))
        for m in re.finditer(
            r'\b(?:bind|bind_fn)\(\s*[A-Za-z_][A-Za-z0-9_]*\s*\?\s*"([^"]+)"\s*:\s*"([^"]+)"',
            txt,
        ):
            syms.add(m.group(1))
            syms.add(m.group(2))
        for m in re.finditer(r'\bimports\[\s*"([^"]+)"\s*\]', txt):
            syms.add(m.group(1))
        # Handle key = at ? "openat" : "open" + __<key>_2 + <key>64 and for (std::string key : {...}) + key+"64"
        for m in re.finditer(
            r'key\s*=\s*[A-Za-z_][A-Za-z0-9_]*\s*\?\s*"([^"]+)"\s*:\s*"([^"]+)"',
            txt,
        ):
            for k in (m.group(1), m.group(2)):
                syms.add(k)
                syms.add(f"__{k}_2")
                syms.add(f"{k}64")
        for m in re.finditer(
            r'for\s*\(\s*std::string\s+key\s*:\s*\{([^}]+)\}\s*\)\s*\{((?:[^{}]|\{[^{}]*\})*)\}',
            txt,
        ):
            has_64 = '"64"' in m.group(2)
            for sm in re.finditer(r'"([A-Za-z_][A-Za-z0-9_]*)"', m.group(1)):
                syms.add(sm.group(1))
                if has_64:
                    syms.add(sm.group(1) + "64")
        # String arrays like compatible[] = { ... } or for (auto name : { ... })
        for m in re.finditer(
            r'(?:compatible\[\]\s*=|for\s*\(\s*(?:auto|std::string)\s+\w+\s*:)\s*\{([^}]+)\}',
            txt,
        ):
            for sm in re.finditer(r'"([A-Za-z_][A-Za-z0-9_]*)"', m.group(1)):
                syms.add(sm.group(1))
    return syms


def classify_symbol(sym: str) -> str:
    if re.match(r"^(gl|egl)[A-Z]", sym):
        return "gles/egl"
    if sym.startswith(("AMedia", "AMEDIAFORMAT_KEY_")):
        return "mediandk"
    if sym.startswith(("ACamera", "ACapture", "AImage")):
        return "camera2ndk"
    if sym == "get_crc_table" or sym.startswith(("deflate", "inflate", "gz", "crc32", "adler32", "compress", "uncompress", "zlib", "zError")):
        return "zlib"
    if sym.startswith("sig") or "sigmask" in sym:
        return "signal/sigset"
    if sym.startswith(("pthread_", "sem_")):
        return "pthread/sem"
    if sym.endswith("_chk") or sym.startswith("__FD_"):
        return "fortify"
    if sym.startswith(("regcomp", "regexec", "regerror", "regfree")):
        return "regex"
    if sym.startswith(("getaddrinfo", "freeaddrinfo", "getnameinfo", "gai_", "inet_", "recv", "send", "socket", "bind", "connect", "accept", "listen", "setsockopt", "getsockopt")):
        return "socket/netdb"
    if sym.startswith(("vprintf", "vfprintf", "vsprintf", "vsnprintf", "vfscanf", "vsscanf", "vscanf")):
        return "stdio/va_list"
    if sym.startswith(("fork", "vfork", "exec", "waitpid", "wait4", "ptrace", "kill", "tkill", "tgkill")):
        return "process/debug"
    if sym.startswith(("__android_log",)):
        return "liblog"
    if sym.startswith(("dl", "android_dl", "android_get_", "__cfi_")):
        return "libdl"
    return "libc/other"


def ndk_exports(so_path: Path, readelf: str) -> set[str]:
    p = subprocess.run([readelf, "--dyn-syms", "--wide", str(so_path)], capture_output=True, text=True, check=True)
    out: set[str] = set()
    for line in p.stdout.splitlines():
        parts = line.split()
        if len(parts) < 8 or not parts[0].endswith(":"):
            continue
        # The registry includes data such as libc's environ and libm's signgam.
        if (parts[6] not in ("UND", "ABS") and parts[3] in ("FUNC", "OBJECT")
                and parts[4] in ("GLOBAL", "WEAK") and parts[5] in ("DEFAULT", "PROTECTED")):
            out.add(parts[7].split("@")[0])
    return out


def audit_ndk(lib_dir: Path, readelf: str, dyn: set[str], mac: set[str], details: bool = False) -> None:
    print("\n=== NDK API 35 Sysroot Family Coverage ===")
    for lib_name in (
        "libc.so", "libz.so", "libm.so", "libdl.so", "liblog.so",
        "libstdc++.so", "libnativehelper.so", "libsync.so", "libicu.so",
        "libnativewindow.so", "libjnigraphics.so", "libaaudio.so",
        "libOpenSLES.so", "libmediandk.so", "libandroid.so", "libEGL.so", "libvulkan.so",
    ):
        so = lib_dir / lib_name
        if not so.is_file():
            continue
        exps = ndk_exports(so, readelf)
        if lib_name == "libz.so":
            # Historical implementation details exported by the NDK stub.
            exps = {s for s in exps if not s.startswith("_tr_") and s not in ("_dist_code", "_length_code")}
        dyn_miss = sorted(exps - dyn)
        mac_miss = sorted(exps - mac)
        print(
            f"  {lib_name:18s} total={len(exps):3d} | "
            f"Dynarmic={len(exps)-len(dyn_miss):3d}/{len(exps):3d} (miss {len(dyn_miss):2d}) | "
            f"macOS={len(exps)-len(mac_miss):3d}/{len(exps):3d} (miss {len(mac_miss):2d})"
        )
        if lib_name == "libc.so":
            for backend, registered, darwin in (("Dynarmic", dyn, False), ("Rewriter", mac, True)):
                status = libc_status(REPO_ROOT, exps, registered, darwin)
                counts = Counter(status.values())
                print(f"    {backend} libc semantics: " + " ".join(
                    f"{tier}={counts[tier]}" for tier in sorted(counts)))
                if details:
                    for name, tier in status.items():
                        print(f"    {backend}\t{tier}\t{name}")
        if dyn_miss:
            print(f"    Dynarmic missing: {dyn_miss[:15]}")
        if mac_miss and mac_miss != dyn_miss:
            print(f"    macOS missing:    {mac_miss[:15]}")


def apk_elf_symbols(output: str) -> tuple[bool, set[str], set[str]]:
    """Return executable flag, public definitions and non-weak imports from readelf."""
    # Android packages independent helper executables as .so files too. PIE and
    # ordinary DSOs both use ET_DYN. A non-zero entry point alone is insufficient.
    executable = bool(re.search(
        r"^\s*(?:Type:\s+EXEC\b|INTERP\s+)|\(FLAGS_1\)[^\n]*\bPIE\b",
        output, re.MULTILINE,
    ))
    definitions: set[str] = set()
    imports: set[str] = set()
    for line in output.splitlines():
        parts = line.split()
        if len(parts) < 8 or not parts[0].endswith(":"):
            continue
        bind, visibility, ndx, name = parts[4], parts[5], parts[6], parts[7].split("@")[0]
        if not name or bind not in ("GLOBAL", "WEAK", "UNIQUE"):
            continue
        if ndx == "UND":
            if bind != "WEAK":
                imports.add(name)
        elif visibility in ("DEFAULT", "PROTECTED") and ndx != "ABS":
            definitions.add(name)
    return executable, definitions, imports


def read_guest_elf(so: Path, readelf: str, name: str) -> str | None:
    result = subprocess.run(
        [readelf, "-h", "-l", "-d", "--dyn-syms", "--wide", str(so)],
        capture_output=True, text=True, errors="replace",
    )

    def has_symbols(output: str) -> bool:
        return bool(re.search(r"^\s*\d+:\s+\S+\s+\d+\s+\S+\s+(?:GLOBAL|WEAK|UNIQUE|LOCAL)\b",
                              output, re.MULTILINE))

    if not result.returncode and not result.stderr and has_symbols(result.stdout):
        return result.stdout
    # Some packaged libraries have incomplete section tables. GNU readelf
    # can follow PT_DYNAMIC directly even when the section scan fails.
    fallback = shutil.which("greadelf") or shutil.which("readelf")
    if fallback:
        dynamic = subprocess.run(
            [fallback, "-W", "-h", "-l", "-d", "-D", "-s", str(so)],
            capture_output=True, text=True, errors="replace",
        )
        if not dynamic.returncode and has_symbols(dynamic.stdout):
            print(f"  {name}: read dynamic symbols via readelf -D")
            return dynamic.stdout
    reason = (result.stderr or "no readable dynamic symbols").splitlines()[0]
    if not result.returncode and has_symbols(result.stdout):
        print(f"  Warning: {name}: partial symbol scan ({reason})")
        return result.stdout
    print(f"  Skipped {name}: {reason}")
    return None


def audit_apk(apk_path: Path, readelf: str, dyn: set[str], mac: set[str]) -> None:
    libraries: dict[str, set[str]] = {}
    executables: dict[str, set[str]] = {}
    providers: dict[str, set[str]] = defaultdict(set)
    needed: dict[str, set[str]] = {}
    aliases: dict[str, set[str]] = defaultdict(set)
    skipped = 0
    with tempfile.TemporaryDirectory(prefix="artlet-abi-audit-") as td, zipfile.ZipFile(apk_path) as zf:
        so = Path(td) / "member.so"
        for entry in zf.infolist():
            if not entry.filename.startswith("lib/arm64-v8a/") or not entry.filename.endswith(".so"):
                continue
            name = entry.filename.removeprefix("lib/arm64-v8a/")
            # Use a fixed scratch path instead of trusting a ZIP entry as a filename.
            with zf.open(entry) as source, so.open("wb") as dest:
                magic = source.read(4)
                if magic != b"\x7fELF":
                    print(f"  Skipped {name}: non-ELF member")
                    skipped += 1
                    continue
                dest.write(magic)
                shutil.copyfileobj(source, dest)
            output = read_guest_elf(so, readelf, name)
            if output is None:
                skipped += 1
                continue
            executable, definitions, imports = apk_elf_symbols(output)
            needed[name] = set(re.findall(r"\(NEEDED\).*?\[([^]]+)\]", output))
            if executable:
                executables[name] = imports
            else:
                libraries[name] = imports
                aliases[name].add(name)
                for soname in re.findall(r"\(SONAME\).*?\[([^]]+)\]", output):
                    aliases[soname].add(name)
                for symbol in definitions:
                    providers[symbol].add(name)

    # A sibling DSO may be loaded globally, but co-packaging alone is
    # insufficient evidence. Track direct and transitive DT_NEEDED edges.
    direct = {name: {lib for dep in deps for lib in aliases[dep]} for name, deps in needed.items()}
    reachable = {}
    for name, deps in direct.items():
        seen = {name}
        pending = list(deps)
        while pending:
            lib = pending.pop()
            if lib not in seen:
                seen.add(lib)
                pending.extend(direct[lib] - seen)
        reachable[name] = seen

    print(f"\n=== APK arm64-v8a Import Audit: {apk_path.name} "
          f"(shared libraries: {len(libraries)}, executables: {len(executables)}) ===")
    if skipped:
        print(f"  Skipped members: {skipped}")
    for label, table in (("Linux ARM64 Dynarmic", dyn), ("macOS ARM64 Rewriter", mac)):
        by_family: dict[str, Counter[str]] = defaultdict(Counter)
        def unresolved(sym: str) -> bool:
            return sym not in table and not re.match(r"^gl[A-Z]", sym)

        via_dependency = Counter()
        conditional = Counter()
        for name, imports in libraries.items():
            for sym in sorted(filter(unresolved, imports)):
                sources = providers.get(sym, set())
                if not sources:
                    by_family[classify_symbol(sym)][sym] += 1
                elif sources & direct[name]:
                    via_dependency["direct"] += 1
                elif sources & reachable[name]:
                    via_dependency["transitive"] += 1
                else:
                    conditional[sym] += 1
        print(f"  In-APK imports via DT_NEEDED: {via_dependency['direct']} direct, "
              f"{via_dependency['transitive']} transitive")
        if conditional:
            print(f"  Same APK only (visibility unverified): {len(conditional)} unique: "
                  + ", ".join(sorted(conditional)[:12]))
        total_unique = sum(len(c) for c in by_family.values())
        print(f"\n  [{label}] Shared libraries: {total_unique} unique missing non-weak symbols")
        for fam, counts in sorted(by_family.items(), key=lambda kv: -sum(kv[1].values())):
            top = ", ".join(f"{s}({n})" for s, n in counts.most_common(8))
            print(f"    {fam:16s} ({len(counts):3d} syms): {top}")
        for name, imports in sorted(executables.items()):
            missing = sorted(sym for sym in imports
                             if unresolved(sym) and not providers.get(sym, set()) & reachable[name])
            print(f"    Executable {name} (separate process): {len(missing)} missing"
                  + (f" ({', '.join(missing)})" if missing else ""))


def main() -> int:
    ap = argparse.ArgumentParser(description="Audit Artlet ARM64 NDK/Bionic ABI coverage and backend parity.")
    ap.add_argument("--ndk", type=Path, default=None, help="Android NDK root for sysroot library coverage")
    ap.add_argument("--apk", type=Path, default=None, help="APK path to audit all arm64-v8a .so imports")
    ap.add_argument("--libc-details", action="store_true", help="show the review tier of each libc export (--ndk)")
    args = ap.parse_args()
    if args.libc_details and args.ndk is None:
        ap.error("--libc-details requires --ndk")

    shared = extract_shared_abi_symbols(REPO_ROOT)
    dyn = extract_dynarmic_symbols(REPO_ROOT, shared)
    mac = extract_macos_rewriter_symbols(REPO_ROOT, shared)

    print(f"Shared ARM64 family symbols : {len(shared)}")
    print(f"Linux ARM64 Dynarmic total  : {len(dyn)}")
    print(f"macOS ARM64 Rewriter total  : {len(mac)}")
    print(f"Dynarmic-only count         : {len(dyn - mac)}")
    print(f"macOS-only count            : {len(mac - dyn)}")

    readelf = shutil.which("llvm-readelf") or shutil.which("readelf")
    if args.ndk is not None:
        host = {"darwin": "darwin-x86_64", "win32": "windows-x86_64"}.get(sys.platform, "linux-x86_64")
        toolchain = args.ndk / "toolchains/llvm/prebuilt" / host
        lib_dir = toolchain / "sysroot/usr/lib/aarch64-linux-android/35"
        if not (lib_dir / "libz.so").is_file():
            ap.error(f"NDK API 35 ARM64 sysroot with libz.so not found under {toolchain}")
        # macOS normally has no system readelf. Use the same NDK tool for APKs.
        readelf = shutil.which("llvm-readelf", path=str(toolchain / "bin")) or readelf
        if not readelf:
            ap.error("NDK audit requires llvm-readelf or readelf")
        audit_ndk(lib_dir, readelf, dyn, mac, args.libc_details)
    if args.apk is not None:
        if not readelf:
            ap.error("APK audit requires llvm-readelf or readelf, or supply --ndk")
        audit_apk(args.apk, readelf, dyn, mac)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
