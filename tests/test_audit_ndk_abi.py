"""Regression tests for the APK auditor. No device or NDK needed."""

import contextlib
import io
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import audit_ndk_abi as audit


class ApkAuditTest(unittest.TestCase):
    def test_registration_is_not_a_semantic_guarantee(self):
        exports = {"getpt", "tee", "login_tty", "fork", "mount", "forkpty", "posix_spawn",
                   "posix_spawnattr_init", "sigignore", "unreviewed", "absent"}
        registered = exports - {"absent"}
        status = audit.libc_status(audit.REPO_ROOT, exports, registered, True)
        self.assertEqual(status, {
            "getpt": "IMPLEMENTED", "tee": "PARTIAL", "login_tty": "PARTIAL",
            "fork": "RESTRICTED", "mount": "RESTRICTED", "forkpty": "ENOSYS",
            "posix_spawn": "ENOSYS", "posix_spawnattr_init": "STUB_DEFAULT",
            "sigignore": "NO_OP", "unreviewed": "UNREVIEWED", "absent": "MISSING",
        })
        self.assertEqual(audit.libc_status(audit.REPO_ROOT, exports, registered, False)["tee"], "IMPLEMENTED")

    def test_program_headers_and_flags(self):
        for indicator in ("Type: EXEC (Executable file)", "  INTERP 0x000010",
                          "0x000000006ffffffb (FLAGS_1) Flags: NOW PIE"):
            with self.subTest(indicator=indicator):
                self.assertTrue(audit.apk_elf_symbols(indicator)[0])
        self.assertFalse(audit.apk_elf_symbols(
            "Type: DYN (Shared object file)\nEntry point address: 0x5c424\n(FLAGS_1) NOW"
        )[0])

    def test_executable_cannot_supply_dso_imports(self):
        dso = """Type: DYN (Shared object file)
1: 0 0 OBJECT GLOBAL DEFAULT UND helper_data@LIBC
2: 0 0 FUNC WEAK DEFAULT UND optional
3: 0 0 FUNC GLOBAL DEFAULT UND glob
4: 0 0 FUNC GLOBAL DEFAULT UND glFinish
5: 0 0 FUNC GLOBAL DEFAULT UND private_func
6: 0 0 FUNC GLOBAL HIDDEN 1 private_func
7: 0 0 FUNC GLOBAL DEFAULT UND provided
8: 0 0 FUNC GLOBAL DEFAULT UND shared
9: 0 0 FUNC WEAK PROTECTED 2 shared
"""
        pie = """Type: DYN (Shared object file)
  INTERP 0x000020
1: 0 4 OBJECT GLOBAL DEFAULT 2 helper_data
2: 0 0 FUNC GLOBAL DEFAULT UND __libc_init@LIBC
"""
        with tempfile.TemporaryDirectory() as tmp:
            apk = Path(tmp) / "audit.apk"
            with zipfile.ZipFile(apk, "w") as zf:
                zf.writestr("lib/arm64-v8a/libmain.so", "\x7fELF\n" + dso)
                zf.writestr("lib/arm64-v8a/libhelper.so", "\x7fELF\n" + pie)
                zf.writestr("lib/x86_64/libhelper.so", pie)

            def readelf(args, **kwargs):
                return subprocess.CompletedProcess(args, 0, Path(args[-1]).read_text())

            out = io.StringIO()
            with patch.object(audit.subprocess, "run", readelf), contextlib.redirect_stdout(out):
                audit.audit_apk(apk, "readelf", {"provided"}, {"provided"})
        text = out.getvalue()
        self.assertIn("shared libraries: 1, executables: 1", text)
        self.assertEqual(text.count("Shared libraries: 3 unique"), 2)
        for symbol in ("helper_data", "private_func", "glob"):
            self.assertEqual(text.count(symbol + "(1)"), 2)
        self.assertEqual(text.count("libhelper.so (separate process): 1 missing (__libc_init)"), 2)


    def test_dependency_scope_and_non_elf(self):
        modules = {
            "a.so": """(NEEDED) Shared library: [b.so]
1: 0 0 FUNC GLOBAL DEFAULT UND direct
2: 0 0 FUNC GLOBAL DEFAULT UND indirect
3: 0 0 FUNC GLOBAL DEFAULT UND sibling
""",
            "renamed.so": """(SONAME) Library soname: [b.so]
(NEEDED) Shared library: [c.so]
1: 0 4 FUNC GLOBAL DEFAULT 1 direct
""",
            "c.so": """(NEEDED) Shared library: [b.so]
1: 0 4 FUNC GLOBAL DEFAULT 1 indirect
""",
            "other.so": "1: 0 4 FUNC GLOBAL DEFAULT 1 sibling",
        }
        with tempfile.TemporaryDirectory() as tmp:
            apk = Path(tmp) / "scope.apk"
            with zipfile.ZipFile(apk, "w") as zf:
                zf.writestr("lib/arm64-v8a/data.so", b"metadata")
                for lib, body in modules.items():
                    zf.writestr("lib/arm64-v8a/" + lib, "\x7fELF\n" + body)

            def readelf(args, **kwargs):
                return subprocess.CompletedProcess(args, 0, Path(args[-1]).read_text())

            out = io.StringIO()
            with patch.object(audit.subprocess, "run", readelf), contextlib.redirect_stdout(out):
                audit.audit_apk(apk, "readelf", set(), set())
        text = out.getvalue()
        self.assertIn("Skipped data.so: non-ELF", text)
        self.assertIn("DT_NEEDED: 1 direct, 1 transitive", text)
        self.assertIn("visibility unverified): 1 unique: sibling", text)

    def test_empty_dso_has_only_local_null_symbol(self):
        local = subprocess.CompletedProcess([], 0, "0: 0000 0 NOTYPE LOCAL DEFAULT UND")
        with patch.object(audit.subprocess, "run", return_value=local) as run:
            self.assertEqual(audit.read_guest_elf(Path("empty.so"), "llvm-readelf", "empty"), local.stdout)
            self.assertEqual(run.call_count, 1)

    def test_dynamic_table_fallback(self):
        failed = subprocess.CompletedProcess([], 1, "", "bad sections")
        ok = subprocess.CompletedProcess([], 0, "1: 0 0 FUNC GLOBAL DEFAULT UND valid")
        with patch.object(audit.shutil, "which", return_value="readelf"), \
                patch.object(audit.subprocess, "run", side_effect=[failed, ok]) as run, \
                contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(audit.read_guest_elf(Path("test.so"), "llvm-readelf", "test"), ok.stdout)
            self.assertIn("-D", run.call_args.args[0])


if __name__ == "__main__":
    unittest.main()
