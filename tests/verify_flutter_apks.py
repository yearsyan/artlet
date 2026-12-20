#!/usr/bin/env python3
"""
Unmodified Flutter APK tests for Linux x86_64 and macOS arm64.

On macOS use the arm64-v8a releases. Both apps run through the Rewriter
and ANGLE. The llvmpipe case applies only to Linux.
On Linux, --kanade-arm64-apk additionally checks the Dynarmic path with
an arm64-v8a APK. The native x86_64 run cannot exercise this path.

Verifies:
  1. Primary Flutter APK (kanade-x64.apk — Skia GLES, DEFLATED .so extraction) on:
     - Accelerated host GPU (--renderer auto)
     - Software llvmpipe GPU (--renderer gpu, LIBGL_ALWAYS_SOFTWARE=1)
     Boots, verifies libflutter.so + libapp.so loaded, captures non-placeholder Flutter UI,
     injects a real touch tap (theme toggle), proves Dart-rendered frame SHA-256 changes,
     and verifies clean graceful teardown (rc=0, destroyVmRc=0, liveGpuSurfaces=0, uncaughtErrorCount=0).
  2. Secondary Modern Flutter 3.x APK (butterfly-x64.apk — Impeller OpenGLES + PDFium + Rust) on:
     - Accelerated host GPU (--renderer auto)
     Verifies Impeller OpenGLES backend active, loads all 5 guest .so modules cleanly,
     captures rendered Material3 Flutter UI, taps Settings navigation tab, proves Impeller
     frame updates (SHA-256 changes), and verifies clean graceful teardown.
"""

import argparse
import hashlib
import json
import os
import pathlib
import shutil
import struct
import subprocess
import sys
import time
import zlib


def ctl(bin_path: str, data_dir: pathlib.Path, *args: str, timeout: float = 15.0) -> str:
    p = subprocess.run(
        [bin_path, "ctl", "--data-dir", str(data_dir), *args],
        capture_output=True,
        text=True,
        timeout=timeout,
    )
    if p.returncode != 0:
        raise AssertionError(f"ctl {' '.join(args)} failed rc={p.returncode}\n{p.stdout}\n{p.stderr}")
    return p.stdout


def ctl_json(bin_path: str, data_dir: pathlib.Path, *args: str, timeout: float = 15.0):
    return json.loads(ctl(bin_path, data_dir, *args, timeout=timeout))


def read_png_rgba(path: pathlib.Path):
    data = path.read_bytes()
    assert data[:8] == b"\x89PNG\r\n\x1a\n", f"Invalid PNG header: {path}"
    pos = 8
    w = h = 0
    idat = bytearray()
    while pos < len(data):
        length = struct.unpack(">I", data[pos:pos + 4])[0]
        ctype = data[pos + 4:pos + 8]
        payload = data[pos + 8:pos + 8 + length]
        pos += 12 + length
        if ctype == b"IHDR":
            w, h, bit_depth, color_type = struct.unpack(">IIBB", payload[:10])
            assert bit_depth == 8 and color_type == 6, f"Expected RGBA8 PNG, got {(bit_depth, color_type)}"
        elif ctype == b"IDAT":
            idat.extend(payload)
        elif ctype == b"IEND":
            break
    raw = zlib.decompress(bytes(idat))
    stride = w * 4
    rows = []
    prev = bytes(stride)
    idx = 0
    for _ in range(h):
        ftype = raw[idx]
        idx += 1
        scan = bytearray(raw[idx:idx + stride])
        idx += stride
        if ftype == 1:
            for i in range(4, stride):
                scan[i] = (scan[i] + scan[i - 4]) & 0xFF
        elif ftype == 2:
            for i in range(stride):
                scan[i] = (scan[i] + prev[i]) & 0xFF
        elif ftype == 3:
            for i in range(stride):
                a = scan[i - 4] if i >= 4 else 0
                scan[i] = (scan[i] + ((a + prev[i]) >> 1)) & 0xFF
        elif ftype == 4:
            for i in range(stride):
                a = scan[i - 4] if i >= 4 else 0
                b = prev[i]
                c = prev[i - 4] if i >= 4 else 0
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                scan[i] = (scan[i] + pr) & 0xFF
        prev = bytes(scan)
        rows.append(prev)
    return w, h, rows


def image_stats(path: pathlib.Path):
    w, h, rows = read_png_rgba(path)
    unique_colors = set()
    luma_sum = 0
    samples = 0
    for y in range(0, h, 4):
        row = rows[y]
        for x in range(0, w, 4):
            off = x * 4
            r, g, b = row[off], row[off + 1], row[off + 2]
            unique_colors.add((r >> 3, g >> 3, b >> 3))
            luma_sum += (r * 3 + g * 6 + b) // 10
            samples += 1
    raw_bytes = b"".join(rows)
    sha = hashlib.sha256(raw_bytes).hexdigest()
    return {
        "width": w,
        "height": h,
        "unique_bins": len(unique_colors),
        "avg_luma": luma_sum / max(1, samples),
        "sha256": sha,
    }


def wait_for_flutter_frame(bin_path: str, data_dir: pathlib.Path, proc, min_unique_bins: int = 8,
                           timeout: float = 20.0):
    deadline = time.time() + timeout
    tmp_png = data_dir.parent / "probe.png"
    last_st = None
    last_img = None
    while time.time() < deadline:
        if proc.poll() is not None:
            raise AssertionError(f"Artlet exited early with rc={proc.returncode}")
        if (data_dir / "artlet.sock").exists():
            try:
                st = ctl_json(bin_path, data_dir, "status")
                last_st = st
                gfx = st.get("graphics", {})
                if st.get("running") and gfx.get("eglSwaps", 0) >= 1 and gfx.get("childFramesPublished", 0) >= 1:
                    ctl(bin_path, data_dir, "snapshot", str(tmp_png))
                    img = image_stats(tmp_png)
                    last_img = img
                    if img["unique_bins"] >= min_unique_bins:
                        return st, img, tmp_png
            except Exception:
                pass
        time.sleep(0.2)
    raise AssertionError(f"Timed out waiting for rendered Flutter frame; last_st={last_st}, last_img={last_img}")


def verify_flutter_apk(bin_path: str,
                       runtime_pack: str,
                       apk_path: str,
                       label: str,
                       renderer_arg: str,
                       extra_env: dict,
                       expected_libs,
                       tap_xy,
                       expect_log_substring: str = None,
                       out_png: str = None,
                       out_after_png: str = None,
                       arm64_backend: str = None):
    tmp_dir = pathlib.Path(os.path.join("/tmp", f"artlet-m22c-flutter-{label}-{os.getpid()}"))
    shutil.rmtree(tmp_dir, ignore_errors=True)
    data_dir = tmp_dir / "data"
    data_dir.mkdir(parents=True)
    log_path = tmp_dir / "run.log"

    cmd = [
        bin_path,
        "--runtime-pack", runtime_pack,
        "--apk", apk_path,
        "--data-dir", str(data_dir),
        "--width", "480",
        "--height", "800",
        "--dpi", "320",
        "--renderer", renderer_arg,
        "--headless",
    ]
    env = os.environ.copy()
    env["ARTLET_SHUTDOWN_DIAG"] = "1"
    env.update(extra_env)

    log_f = log_path.open("w")
    proc = subprocess.Popen(cmd, stdout=log_f, stderr=subprocess.STDOUT, env=env)
    try:
        st0, img0, _ = wait_for_flutter_frame(bin_path, data_dir, proc, min_unique_bins=8, timeout=25.0)
        # Allow any initial Flutter animation/icon decode to settle for 1.5s, then take baseline snapshot.
        time.sleep(1.5)
        png_before = tmp_dir / "before.png"
        ctl(bin_path, data_dir, "snapshot", str(png_before))
        before_stats = image_stats(png_before)
        assert before_stats["unique_bins"] >= 8, f"[{label}] Flutter screen looks blank: {before_stats}"
        if sys.platform == "darwin" and label.startswith("butterfly"):
            # A broken GLboolean bridge used to blank the clipped preview
            # while leaving its shadow, the header and navigation intact.
            _, _, rows = read_png_rgba(png_before)
            rgb = rows[420][240 * 4:240 * 4 + 3]
            assert max(rgb) < 235, f"Empty Quickstart preview: {tuple(rgb)}"
        if out_png:
            shutil.copyfile(str(png_before), out_png)

        st_before = ctl_json(bin_path, data_dir, "status")
        assert st_before.get("uncaughtErrorCount", 0) == 0, f"[{label}] Uncaught errors: {st_before}"
        loaded_libs = {m["library"] for m in st_before.get("guestModules", []) if m.get("ready")}
        for req in expected_libs:
            assert req in loaded_libs, f"[{label}] Missing loaded guest module {req}; got {loaded_libs}"

        if sys.platform == "darwin":
            arm64_backend = "rewriter"
        if arm64_backend:
            for module in st_before["guestModules"]:
                if module["library"] in expected_libs:
                    assert module["backend"] == arm64_backend and module["abi"] == "arm64-v8a", module

        # Inject real touch interaction into FlutterSurfaceView and verify Dart re-renders a new frame!
        tx, ty = tap_xy
        ctl(bin_path, data_dir, "tap", str(tx), str(ty))
        if label.startswith("kanade"):
            # Wait for the menu scrim, since first-use shader compilation
            # and ART compilation can delay the transition on a cold start.
            menu = tmp_dir / "menu.png"
            deadline = time.monotonic() + 12
            while time.monotonic() < deadline:
                time.sleep(0.25)
                ctl(bin_path, data_dir, "snapshot", str(menu))
                if image_stats(menu)["avg_luma"] < before_stats["avg_luma"] - 45:
                    break
            else:
                raise AssertionError("Kanade theme menu never opened")
            time.sleep(0.35)
            ctl(bin_path, data_dir, "tap", "152", "220")  # Dark lights out
        changed = False
        after_stats = before_stats
        png_after = tmp_dir / "after.png"
        deadline = time.time() + (14.0 if arm64_backend else 6.0)
        while time.time() < deadline:
            time.sleep(0.8 if arm64_backend else 0.25)
            ctl(bin_path, data_dir, "snapshot", str(png_after))
            after_stats = image_stats(png_after)
            if label.startswith("kanade"):
                # Its mascot animates even when input is broken. A theme toggle
                # must change the brightness of the whole screen.
                if abs(after_stats["avg_luma"] - before_stats["avg_luma"]) < 170:
                    continue
            if after_stats["sha256"] != before_stats["sha256"]:
                changed = True
                break
        if not changed and out_after_png and png_after.exists():
            shutil.copyfile(str(png_after), out_after_png)
        assert changed, f"[{label}] No expected update after tap at ({tx},{ty}): {after_stats}"
        if out_after_png:
            shutil.copyfile(str(png_after), out_after_png)

        st_after = ctl_json(bin_path, data_dir, "status")
        if arm64_backend:
            for counter in ("eglSwaps", "childFramesPublished"):
                assert st_after["graphics"][counter] > st_before["graphics"][counter], counter
        assert st_after.get("uncaughtErrorCount", 0) == 0, f"[{label}] Uncaught errors after tap: {st_after}"

        ctl(bin_path, data_dir, "stop")
        rc = proc.wait(timeout=15)
        log_f.close()
        log_text = log_path.read_text()
        if arm64_backend:
            for fatal in ("unimplemented Android import", "Unhandled exception:",
                          "[Rewriter] callback", "[thread] entry=", "[Artlet][APP_ERROR]"):
                assert fatal not in log_text, f"[{label}] Found {fatal!r} in log"
        assert rc == 0, f"[{label}] Non-zero exit code {rc}:\n{log_text[-2000:]}"
        assert "destroyVmRc=0" in log_text, f"[{label}] Expected destroyVmRc=0:\n{log_text[-2000:]}"
        assert "liveGpuSurfaces=0" in log_text, f"[{label}] Expected liveGpuSurfaces=0:\n{log_text[-2000:]}"
        if expect_log_substring:
            assert expect_log_substring in log_text, (
                f"[{label}] Missing expected backend marker '{expect_log_substring}'"
            )

        gfx = st_after.get("graphics", {})
        print(
            f"[PASS] {label}: pkg={st_after['packageName']} swaps={gfx.get('eglSwaps')} "
            f"childFrames={gfx.get('childFramesPublished')} p50={gfx.get('readbackMsP50')}ms "
            f"bins={before_stats['unique_bins']}->{after_stats['unique_bins']} "
            f"luma={before_stats['avg_luma']:.1f}->{after_stats['avg_luma']:.1f} "
            f"libs={len(loaded_libs)} rc=0"
        )
    except Exception:
        try:
            proc.terminate()
            proc.wait(timeout=5)
        except Exception:
            proc.kill()
        log_f.close()
        if log_path.exists():
            print(f"--- [{label}] Artlet log tail ---")
            print(log_path.read_text()[-2500:])
        raise
    finally:
        shutil.rmtree(tmp_dir, ignore_errors=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", required=True)
    ap.add_argument("--runtime-pack", required=True)
    ap.add_argument("--kanade-apk", required=True)
    if sys.platform.startswith("linux"):
        ap.add_argument("--kanade-arm64-apk", help="Also run ARM64 Kanade through Dynarmic")
    ap.add_argument("--butterfly-apk", required=True)
    ap.add_argument("--out-kanade-png", default=None)
    ap.add_argument("--out-kanade-after-png", default=None)
    ap.add_argument("--out-butterfly-png", default=None)
    ap.add_argument("--out-butterfly-after-png", default=None)
    args = ap.parse_args()

    t0 = time.time()
    darwin = sys.platform == "darwin"
    # Kanade uses Skia GLES.
    verify_flutter_apk(
        args.bin, args.runtime_pack, args.kanade_apk,
        label="kanade-rewriter" if darwin else "kanade-d3d12-gpu",
        renderer_arg="auto",
        extra_env={},
        expected_libs=["libflutter.so", "libapp.so"],
        tap_xy=(240, 56),  # Theme toggle button (Light <-> Dark)
        out_png=args.out_kanade_png,
        out_after_png=args.out_kanade_after_png,
    )
    if not darwin:
        verify_flutter_apk(
            args.bin, args.runtime_pack, args.kanade_apk,
            label="kanade-llvmpipe-gpu",
            renderer_arg="gpu",
            extra_env={"LIBGL_ALWAYS_SOFTWARE": "1"},
            expected_libs=["libflutter.so", "libapp.so"],
            tap_xy=(240, 56),
        )
    runs = 2 if darwin else 3
    if getattr(args, "kanade_arm64_apk", None):
        verify_flutter_apk(
            args.bin, args.runtime_pack, args.kanade_arm64_apk,
            label="kanade-dynarmic",
            renderer_arg="gpu",
            extra_env={},
            expected_libs=["libflutter.so", "libapp.so"],
            tap_xy=(240, 56),
            arm64_backend="dynarmic",
        )
        runs += 1
    # Butterfly uses Impeller GLES, PDFium and two Rust plugins.
    verify_flutter_apk(
        args.bin, args.runtime_pack, args.butterfly_apk,
        label="butterfly-rewriter" if darwin else "butterfly-impeller-gpu",
        renderer_arg="auto",
        extra_env={},
        expected_libs=[
            "libflutter.so",
            "libapp.so",
            "libpdfium.so",
            "libsuper_native_extensions.so",
            "libirondash_engine_context_native.so",
        ],
        tap_xy=(400, 725),  # Settings tab in bottom NavigationBar
        expect_log_substring="Using the Impeller rendering backend (OpenGLES)",
        out_png=args.out_butterfly_png,
        out_after_png=args.out_butterfly_after_png,
    )
    print(f"All {runs} Flutter runs passed in {time.time()-t0:.1f}s")


if __name__ == "__main__":
    main()
