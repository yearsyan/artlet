#!/usr/bin/env python3
"""
Artlet Verification: Unmodified Third-Party Open-Source Android APKs.
Validates real production APKs end-to-end without repackaging or patching:
  1. LibChecker FOSS (View + RecyclerView + Fragment + BottomSheetDialog + OkHttp AndroidDns + Html.fromHtml + PackageManager catalog)
  2. Unitto (R8 Compose + Material3 + Navigation Compose + DataStore + WorkManager + AccessibilityNodeProvider tree)
  3. Read You (R8 Compose + Material You + Hilt + Room + DataStore + OkHttp + Coil + WorkManager + Html.fromHtml)
  4. Neo Store (R8 Compose + Material3 + Room + Coil + PowerExemptionManager + WorkManager)
"""

import argparse
import hashlib
import json
import pathlib
import subprocess
import tempfile
import time


# A daemon can fault after the main thread has already committed to exit(0).
APK_ERROR_MARKERS = ("[APP_ERROR]", "Fatal signal ", "Runtime aborting",
                     "JNI DETECTED ERROR", "Forcing process exit")


def run_ctl(artlet_bin: str, data_dir: pathlib.Path, *args: str) -> dict:
    p = subprocess.run(
        [artlet_bin, "ctl", "--data-dir", str(data_dir), *args],
        capture_output=True,
        text=True,
        timeout=25,
    )
    if p.returncode != 0:
        raise RuntimeError(
            f"ctl {args} failed rc={p.returncode}\nstdout={p.stdout}\nstderr={p.stderr}"
        )
    return json.loads(p.stdout)


def get_nodes(artlet_bin: str, data_dir: pathlib.Path) -> list[dict]:
    resp = run_ctl(artlet_bin, data_dir, "tree")
    nodes = resp.get("tree", resp.get("nodes", []))
    return nodes if isinstance(nodes, list) else []


def node_center(node: dict) -> tuple[int, int]:
    b = node["bounds"]
    if isinstance(b, list):
        return (b[0] + b[2]) // 2, (b[1] + b[3]) // 2
    return (b["left"] + b["right"]) // 2, (b["top"] + b["bottom"]) // 2


def node_top(node: dict) -> int:
    b = node["bounds"]
    return b[1] if isinstance(b, list) else b["top"]


def wait_for_ready(proc: subprocess.Popen, artlet_bin: str, data_dir: pathlib.Path, log_path: pathlib.Path,
                   timeout_s: float = 20.0, *, wait_sdl: bool = False):
    t0 = time.monotonic()
    while time.monotonic() - t0 < timeout_s:
        # The control socket opens before SDL selects a renderer. SDL may
        # replace the initial X11 window while creating its GL context.
        if (data_dir / "artlet.sock").exists() and (
            not wait_sdl or "SDL3 first frame video=" in log_path.read_text(errors="replace")
        ):
            try:
                st = run_ctl(artlet_bin, data_dir, "status")
                if st.get("running"):
                    return st
            except Exception:
                pass
        if proc.poll() is not None:
            raise RuntimeError(
                f"artlet exited early rc={proc.returncode}\nLOG:\n{log_path.read_text(errors='replace')[-12000:]}"
            )
        time.sleep(0.1)
    raise RuntimeError(f"timed out waiting for ready\nLOG:\n{log_path.read_text(errors='replace')[-12000:]}")


def wait_for_node(artlet_bin: str, data_dir: pathlib.Path, pred, timeout_s: float = 10.0) -> dict:
    t0 = time.monotonic()
    last_texts = []
    while time.monotonic() - t0 < timeout_s:
        nodes = get_nodes(artlet_bin, data_dir)
        last_texts = [n.get("text") for n in nodes if n.get("text")][:25]
        for n in nodes:
            if pred(n):
                return n
        time.sleep(0.15)
    raise AssertionError(f"Timed out waiting for matching node; visible texts={last_texts}")


def run_apk_session(artlet_bin: str,
                    runtime_pack: str,
                    apk_path: pathlib.Path,
                    extra_args: list[str],
                    steps_fn,
                    renderer: str = "cpu",
                    require_gpu: bool = False):
    # Darwin limits the Unix socket path to 104 bytes.
    with tempfile.TemporaryDirectory(prefix="artlet-apks-", dir="/tmp") as td:
        td_path = pathlib.Path(td)
        data_dir = td_path / "data"
        data_dir.mkdir()
        log_path = td_path / "app.log"

        cmd = [
            artlet_bin,
            "--runtime-pack", runtime_pack,
            "--apk", str(apk_path),
            "--data-dir", str(data_dir),
            "--renderer", renderer,
            "--headless",
            "--width", "720",
            "--height", "1280",
            *extra_args,
        ]
        with log_path.open("w") as log_f:
            proc = subprocess.Popen(cmd, stdout=log_f, stderr=subprocess.STDOUT)
            try:
                wait_for_ready(proc, artlet_bin, data_dir, log_path, timeout_s=50.0)
                steps_fn(data_dir, log_path)
                st = run_ctl(artlet_bin, data_dir, "status")
                assert st["uncaughtErrorCount"] == 0 and not st.get("lastError"), (
                    f"{apk_path.name} had uncaught errors: {st}\nLOG:\n{log_path.read_text(errors='replace')[-12000:]}"
                )
                if renderer == "gpu" or require_gpu:
                    gfx = st.get("graphics", {})
                    assert gfx.get("selected") == "gpu" and gfx.get("activeWindowRenderer") == "gpu", (
                        f"{apk_path.name} did not run on GPU: {gfx}"
                    )
                    assert gfx.get("publishedGpuFrames", 0) > 0 and gfx.get("commitFailures", 0) == 0, (
                        f"{apk_path.name} GPU telemetry error: {gfx}"
                    )
                run_ctl(artlet_bin, data_dir, "stop")
                rc = proc.wait(timeout=10)
                log = log_path.read_text(errors="replace")
                for marker in APK_ERROR_MARKERS:
                    assert marker not in log, f"{marker} during APK lifecycle\n{log[-3000:]}"
                if "Standalone app process exited cleanly after lifecycle teardown" in log:
                    print("  Stop completed via standalone process exit after lifecycle teardown")
                assert not (data_dir / "artlet.sock").exists(), "control socket leaked"
                assert rc == 0, (
                    f"{apk_path.name} exited with rc={rc}\nLOG:\n{log_path.read_text(errors='replace')[-12000:]}"
                )
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait()


def verify_libchecker(bin_path: str, pack: str, apk: pathlib.Path, packages_dir: pathlib.Path,
                      out_dir: pathlib.Path | None, skip_public_net: bool,
                      renderer: str = "cpu", require_gpu: bool = False):
    def check_screen(data_dir, activity, name):
        run_ctl(bin_path, data_dir, "wait-idle", "ui")
        status = run_ctl(bin_path, data_dir, "status")
        assert status["packageName"] == "com.absinthe.libchecker", status
        assert status["activityName"].endswith("." + activity), status
        assert status["uncaughtErrorCount"] == 0 and not status.get("lastError"), status
        if out_dir:
            path = out_dir / f"m111_verify_libchecker_{name}.png"
            path.unlink(missing_ok=True)
            run_ctl(bin_path, data_dir, "snapshot", str(path))
            png = path.read_bytes()
            assert png[:8] == b"\x89PNG\r\n\x1a\n" and png[-8:-4] == b"IEND", path
            assert int.from_bytes(png[16:20], "big") == 720 and int.from_bytes(png[20:24], "big") == 1280, path
            print(f"  {name} {activity} 720x1280 sha256={hashlib.sha256(png).hexdigest()}")

    def steps(data_dir: pathlib.Path, _log: pathlib.Path):
        run_ctl(bin_path, data_dir, "wait-idle", "ui")
        # Wait for package list to render an on-screen app row that has native libraries
        # (above the bottom nav bar), let UI stabilize, then fetch fresh bounds.
        def visible_app_row(n):
            b = n.get("bounds") or [0, 0, 0, 0]
            top, bottom = b[1], b[3]
            txt = n.get("text") or ""
            return (120 <= top < 900 and bottom <= 1080
                    and ("com." in txt or "org." in txt or "dev." in txt)
                    and any(k in txt for k in ("Neo Store", "Unitto", "Calculator", "Feeder", "Read You")))

        wait_for_node(bin_path, data_dir, visible_app_row, timeout_s=10.0)
        check_screen(data_dir, "MainActivity", "main")
        app_row = wait_for_node(bin_path, data_dir, visible_app_row, timeout_s=10.0)
        print("  Catalog item", app_row.get("text"))
        cx, cy = node_center(app_row)
        run_ctl(bin_path, data_dir, "tap", str(cx), str(cy))
        wait_for_node(
            bin_path, data_dir,
            lambda n: "Native libraries" in (n.get("text") or "") or "Activities" in (n.get("text") or ""),
            timeout_s=10.0,
        )

        # Open a library detail BottomSheetDialog (exercises ext.jar Html.fromHtml + OkHttp AndroidDns).
        lib_row = wait_for_node(
            bin_path, data_dir,
            lambda n: 450 < node_top(n) < 1150 and any(k in (n.get("text") or "") for k in ("Jetpack", "AndroidX", ".so")),
            timeout_s=8.0,
        )
        # A text node can have the right value and still occupy zero pixels
        # if requestLayout() was lost during the parent layout pass.
        label = wait_for_node(bin_path, data_dir, lambda n: n.get("text") == "Items count:")
        label_x, label_y = node_center(label)

        def visible_count(n):
            if not (n.get("text") or "").isdecimal() or n.get("role") != "text":
                return False
            b = n["bounds"]
            left, top, right, bottom = b if isinstance(b, list) else (b["left"], b["top"], b["right"], b["bottom"])
            return label_x < left < right and top <= label_y < bottom and int(n["text"]) > 0

        count = wait_for_node(bin_path, data_dir, visible_count, timeout_s=8.0)
        print("  Visible library count", count["text"], count["bounds"])
        check_screen(data_dir, "AppDetailActivity", "detail")
        # The header can grow as package metadata arrives. An early row
        # center may be above the library by the time the detail frame settles.
        library = lib_row["text"]
        lib_row = wait_for_node(
            bin_path, data_dir,
            lambda n: n.get("text") == library and 450 < node_top(n) < 1150,
            timeout_s=8.0,
        )
        print("  Library", library, lib_row["bounds"])
        lx, ly = node_center(lib_row)
        run_ctl(bin_path, data_dir, "tap", str(lx), str(ly))
        wait_for_node(
            bin_path, data_dir,
            lambda n: "win" in (n.get("nodeId") or "") and "Library details" in (n.get("text") or ""),
            timeout_s=10.0,
        )
        if not skip_public_net:
            team = wait_for_node(
                bin_path, data_dir,
                lambda n: "win" in (n.get("nodeId") or "") and "Developer team," in (n.get("text") or ""),
                timeout_s=20.0,
            )
            print("  Network metadata", team["text"])
        check_screen(data_dir, "AppDetailActivity", "dialog")

        # Back #1 dismisses BottomSheetDialog; Back #2 returns to MainActivity.
        run_ctl(bin_path, data_dir, "key", "4")
        run_ctl(bin_path, data_dir, "wait-idle", "ui")
        st = run_ctl(bin_path, data_dir, "status")
        assert st["activityName"].endswith(".AppDetailActivity"), st
        nodes_after_dlg = get_nodes(bin_path, data_dir)
        assert not any("win" in (n.get("nodeId") or "") for n in nodes_after_dlg), "Dialog overlay still present after Back"
        run_ctl(bin_path, data_dir, "key", "4")
        run_ctl(bin_path, data_dir, "wait-idle", "ui")
        check_screen(data_dir, "MainActivity", "returned")

    run_apk_session(bin_path, pack, apk, ["--packages-dir", str(packages_dir)], steps,
                    renderer=renderer, require_gpu=require_gpu)
    print("[PASS] LibChecker FOSS catalog -> AppDetail -> LibDetailDialog -> Back twice -> MainActivity, zero uncaught errors, rc=0")


def verify_unitto(bin_path: str, pack: str, apk: pathlib.Path, out_dir: pathlib.Path | None,
                  renderer: str = "cpu", require_gpu: bool = False):
    def steps(data_dir: pathlib.Path, _log: pathlib.Path):
        run_ctl(bin_path, data_dir, "wait-idle", "ui")
        wait_for_node(bin_path, data_dir, lambda n: (n.get("text") or "") == "Equal", timeout_s=10.0)
        nodes = get_nodes(bin_path, data_dir)
        btns = [n for n in nodes if (n.get("nodeId") or "").startswith("a11y:") and "click" in (n.get("actions") or [])]
        row789 = sorted([b for b in btns if 650 < node_top(b) < 800], key=lambda x: x["bounds"][0])
        plus_node = next(n for n in nodes if (n.get("text") or "") == "Plus")
        eq_node = next(n for n in nodes if (n.get("text") or "") == "Equal")
        assert len(row789) >= 2, f"Expected calculator digit row, found {len(row789)}"
        for target in (row789[0], plus_node, row789[1], eq_node):
            cx, cy = node_center(target)
            run_ctl(bin_path, data_dir, "tap", str(cx), str(cy))
            run_ctl(bin_path, data_dir, "wait-idle", "ui")
        wait_for_node(bin_path, data_dir, lambda n: (n.get("text") or "").strip() == "15", timeout_s=6.0)
        if out_dir:
            run_ctl(bin_path, data_dir, "snapshot", str(out_dir / "m111_verify_unitto_calc.png"))

        menu = next(n for n in nodes if (n.get("text") or "") == "Open menu")
        mx, my = node_center(menu)
        run_ctl(bin_path, data_dir, "tap", str(mx), str(my))
        wait_for_node(bin_path, data_dir, lambda n: (n.get("text") or "") == "Unit converter", timeout_s=6.0)
        run_ctl(bin_path, data_dir, "key", "4")
        run_ctl(bin_path, data_dir, "wait-idle", "ui")

    run_apk_session(bin_path, pack, apk, [], steps, renderer=renderer, require_gpu=require_gpu)
    print("[PASS] Unitto (R8 Compose): 7 + 8 = 15 + Navigation Drawer + Back + rc=0")


def verify_readyou(bin_path: str, pack: str, apk: pathlib.Path, out_dir: pathlib.Path | None,
                   renderer: str = "cpu", require_gpu: bool = False):
    def steps(data_dir: pathlib.Path, _log: pathlib.Path):
        run_ctl(bin_path, data_dir, "wait-idle", "ui")
        agree = wait_for_node(bin_path, data_dir, lambda n: (n.get("text") or "").strip() == "Agree", timeout_s=10.0)
        cx, cy = node_center(agree)
        run_ctl(bin_path, data_dir, "tap", str(cx), str(cy))
        wait_for_node(bin_path, data_dir, lambda n: (n.get("text") or "").strip() == "Feeds", timeout_s=10.0)
        run_ctl(bin_path, data_dir, "wait-idle", "ui")
        if out_dir:
            run_ctl(bin_path, data_dir, "snapshot", str(out_dir / "m111_verify_readyou_home.png"))

    run_apk_session(bin_path, pack, apk, [], steps, renderer=renderer, require_gpu=require_gpu)
    print("[PASS] Read You (R8 Compose+Hilt+Room+Html): Welcome -> Agree -> Home Feeds -> rc=0")


def verify_neostore(bin_path: str, pack: str, apk: pathlib.Path, out_dir: pathlib.Path | None,
                    renderer: str = "cpu", require_gpu: bool = False):
    def steps(data_dir: pathlib.Path, _log: pathlib.Path):
        ign = wait_for_node(bin_path, data_dir, lambda n: (n.get("text") or "").strip() == "Ignore", timeout_s=12.0)
        cx, cy = node_center(ign)
        run_ctl(bin_path, data_dir, "tap", str(cx), str(cy))
        nxt = wait_for_node(bin_path, data_dir, lambda n: (n.get("text") or "").strip() == "Next", timeout_s=10.0)
        cx2, cy2 = node_center(nxt)
        run_ctl(bin_path, data_dir, "tap", str(cx2), str(cy2))
        wait_for_node(bin_path, data_dir, lambda n: (n.get("text") or "").strip() == "Setup: Repositories", timeout_s=10.0)
        run_ctl(bin_path, data_dir, "wait-idle", "ui")
        if out_dir:
            run_ctl(bin_path, data_dir, "snapshot", str(out_dir / "m111_verify_neostore_repos.png"))

    run_apk_session(bin_path, pack, apk, [], steps, renderer=renderer, require_gpu=require_gpu)
    print("[PASS] Neo Store (R8 Compose+Room+PowerExemption): Permissions -> Settings -> Repositories -> rc=0")


def main() -> int:
    ap = argparse.ArgumentParser(description="Verify unmodified third-party open-source APKs")
    ap.add_argument("--bin", required=True, help="Path to artlet binary")
    ap.add_argument("--runtime-pack", required=True, help="Path to Artlet Runtime Pack")
    ap.add_argument("--apks-dir", required=True, help="Directory holding third-party APKs")
    ap.add_argument("--out-dir", default="", help="Optional directory to save PNG snapshots")
    ap.add_argument("--only", choices=("libchecker", "unitto", "readyou", "neostore"),
                    help="Run one target, using other APKs in --apks-dir as the package catalog")
    ap.add_argument("--skip-public-net", action="store_true", help="Skip live internet assertions")
    ap.add_argument("--renderer", default="cpu", choices=("cpu", "gpu", "auto"), help="Renderer mode")
    ap.add_argument("--require-gpu", action="store_true", help="Fail if --renderer auto falls back to CPU")
    args = ap.parse_args()

    apks_dir = pathlib.Path(args.apks_dir)
    out_dir = pathlib.Path(args.out_dir) if args.out_dir else None
    if out_dir:
        out_dir.mkdir(parents=True, exist_ok=True)

    checks = [
        ("libchecker-foss.apk", lambda p: verify_libchecker(args.bin, args.runtime_pack, p, apks_dir, out_dir, args.skip_public_net, args.renderer, args.require_gpu)),
        ("unitto.apk", lambda p: verify_unitto(args.bin, args.runtime_pack, p, out_dir, args.renderer, args.require_gpu)),
        ("readyou.apk", lambda p: verify_readyou(args.bin, args.runtime_pack, p, out_dir, args.renderer, args.require_gpu)),
        ("neostore.apk", lambda p: verify_neostore(args.bin, args.runtime_pack, p, out_dir, args.renderer, args.require_gpu)),
    ]

    if args.only:
        checks = [(name, check) for name, check in checks if name.startswith(args.only)]
        assert len(checks) == 1
    ran = 0
    for fname, fn in checks:
        apk = apks_dir / fname
        if not apk.is_file():
            raise FileNotFoundError(f"Missing expected third-party APK: {apk}")
        print(f"Testing {fname} sha256={hashlib.sha256(apk.read_bytes()).hexdigest()}")
        fn(apk)
        ran += 1

    print(f"\nALL THIRD-PARTY APK CHECKS PASSED ({ran}/{len(checks)})!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
