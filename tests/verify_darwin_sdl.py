#!/usr/bin/env python3
"""Exercise the Cocoa/SDL3 window with unmodified LibChecker FOSS on a logged-in Mac."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import tempfile
import time

from verify_third_party_apks import (
    APK_ERROR_MARKERS, get_nodes, node_center, node_top, run_ctl, wait_for_ready,
)


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


class Window:
    """The test peer sends events to its own window. Control RPCs only observe Android."""

    def __init__(self, proc, work, binary, output):
        self.proc = proc
        self.work = work
        self.binary = str(binary)
        self.output = output
        self.log = work / "window.log"
        self.serial = 0
        self.width = self.height = 0

    def status(self):
        st = run_ctl(self.binary, self.work, "status")
        require(st.get("running") and st["uncaughtErrorCount"] == 0 and not st.get("lastError"), st)
        return st

    def send(self, command):
        self.serial += 1
        self.proc.stdin.write(f"{self.serial} {command}\n".encode())
        self.proc.stdin.flush()
        marker = re.compile(rf"\[window-test {self.serial}\] (.*)\n")
        deadline = time.monotonic() + 8
        while self.proc.poll() is None and time.monotonic() < deadline:
            m = marker.search(self.log.read_text(errors="replace"))
            if m:
                require(not m[1].startswith("FAIL"), (command, m[1]))
                return m[1]
            time.sleep(0.015)
        raise RuntimeError(f"No reply from Cocoa for {command!r}")

    def find(self, pred, timeout=12):
        deadline = time.monotonic() + timeout
        nodes = []
        while time.monotonic() < deadline:
            nodes = get_nodes(self.binary, self.work)
            for n in nodes:
                if pred(n):
                    return n
            time.sleep(0.09)
        raise RuntimeError(f"No matching node. Visible labels {[n['text'][:50] for n in nodes if n['text']][:25]}")

    def size(self, resize=False):
        if resize:
            self.send("resize 604 720")
        for _ in range(40):
            _, w, h, pw, ph = self.send("size").split()
            self.width, self.height = int(w), int(h)
            if not resize or (int(w), int(h)) == (604, 720):
                print(f"Cocoa {w}x{h} points, {pw}x{ph} pixels")
                return
            time.sleep(0.05)
        raise RuntimeError("Cocoa resize failed")

    def point(self, x, y):
        # Independent of SDL's window-to-render conversion.
        scale = min(self.width / 720, self.height / 1280)
        return f"{self.width / 2 + (x - 360) * scale:.2f} {self.height / 2 + (y - 640) * scale:.2f}"

    def click(self, pos, right=False):
        self.send("hover " + pos)
        self.send(("rightDown " if right else "down ") + pos)
        self.send(("rightUp " if right else "up ") + pos)

    def capture(self, name):
        # A node can exist while the previous screen is still animating. Wait
        # for layout and the final presentation before capturing the drawable.
        run_ctl(self.binary, self.work, "wait-idle", "ui")
        frame = self.status()["frameId"]
        quiet_since = time.monotonic()
        deadline = quiet_since + 5
        while time.monotonic() < deadline:
            time.sleep(0.08)
            current = self.status()["frameId"]
            if current != frame:
                frame = current
                quiet_since = time.monotonic()
            elif time.monotonic() - quiet_since >= 0.35:
                break
        require(self.send("capture") == "captured", "SDL render readback failed")
        path = self.output / (name + ".png")
        subprocess.run(
            ["sips", "-s", "format", "png", self.work / "window.bmp", "--out", path],
            check=True,
            stdout=subprocess.DEVNULL,
            timeout=10,
        )
        png = path.read_bytes()
        w, h = (int.from_bytes(png[i : i + 4], "big") for i in (16, 20))
        require(w > 240 and h > 480 and len(png) > 12000, "empty SDL viewport")
        print(f"SDL {name} {w}x{h} sha256={hashlib.sha256(png).hexdigest()}")


def exercise_freeform(win):
    win.find(lambda n: n["text"].startswith("Neo Store,"))
    require(win.status()["display"]["windowMode"] == "freeform", "expected default SDL freeform")
    for title, sizes in (("landscape", [(550, 680), (620, 620), (790, 540)]),
                         ("portrait", [(710, 560), (580, 610), (470, 710)])):
        start = win.status()["frameId"]
        for w, h in sizes:
            win.send(f"resize {w} {h}")
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            st = win.status()
            display = st["display"]
            width, height = display["width"], display["height"]
            if st["frameId"] > start and abs(width / height - w / h) < 0.01:
                break
            time.sleep(0.06)
        else:
            raise AssertionError((title, display))
        win.find(lambda n: n["text"].startswith("Neo Store,"))
        win.capture(title)
        path = win.output / (title + "-android.png")
        run_ctl(win.binary, win.work, "snapshot", str(path.resolve()))
        png = path.read_bytes()
        require(png[16:24] == width.to_bytes(4, "big") + height.to_bytes(4, "big"), display)
        gfx = win.status()["graphics"]
        require(not gfx["commitFailures"] and not gfx["rejectedStaleFrames"], gfx)
        print("PASS Cocoa freeform", title, width, height)


def exercise(win):
    win.find(lambda n: n["text"].startswith("Neo Store,"))
    require(win.status()["packageName"] == "com.absinthe.libchecker", "unexpected APK")
    for _ in range(40):
        if win.send("focus") == "focused":
            break
        time.sleep(0.05)
    else:
        raise RuntimeError("Artlet window has no keyboard focus")
    win.size()
    win.capture("main")

    win.click(win.point(568, 64))
    win.find(lambda n: n["role"] == "edit_text")
    for code, char in ((45, "n"), (14, "e"), (31, "o"), (7, "x")):
        win.send(f"key {code} {ord(char)}")

    def query(value):
        return win.find(lambda n: n["role"] == "edit_text" and n["text"] == value)

    query("neox")
    win.send("key 51 127")
    query("neo")
    win.send("text 中文")
    query("neo中文")
    win.send("key 51 127")
    win.send("key 51 127")
    query("neo")
    row = win.find(lambda n: n["text"].startswith("Neo Store,") and node_top(n) < 200)
    print("PASS AppKit mouse, key input, IME commit, Backspace, filtered search")
    win.capture("search")

    win.size(resize=True)
    _, y = node_center(row)
    pos = win.point(360, y)
    seq = win.status()["inputSequence"]
    win.click("12 " + pos.split()[1])
    time.sleep(0.25)
    require(win.status()["inputSequence"] == seq, "letterbox click reached Android")
    win.click(pos)

    def library(n):
        return ".so," in n["text"] and "Jetpack" in n["text"]

    target = win.find(library)
    require(win.status()["activityName"].endswith(".AppDetailActivity"), "detail not opened")
    print("PASS resized window, letterbox exclusion, Activity launch")
    win.capture("detail")
    wheel = win.point(360, 954)
    win.send("hover " + wheel)
    win.send("wheel " + wheel + " -1")
    win.find(lambda n: library(n) and node_top(n) < node_top(target) - 40)
    time.sleep(0.4)
    row = win.find(library)
    print("PASS SDL wheel scroll", node_top(target), "->", node_top(row))
    seq = win.status()["inputSequence"]
    win.send("hover " + wheel)
    win.send("drag " + wheel + " " + win.point(360, 1110).split()[1])
    for _ in range(50):
        if win.status()["inputSequence"] >= seq + 3:
            break
        time.sleep(0.08)
    else:
        raise RuntimeError(f"Drag did not reach Android: {seq} -> {win.status()['inputSequence']}")
    print("PASS SDL drag down/move/up")
    time.sleep(0.35)
    row = win.find(library)
    win.click(win.point(*node_center(row)))
    win.find(lambda n: "win" in n["nodeId"] and "Library details" in n["text"])
    team = win.find(lambda n: "win" in n["nodeId"] and "Developer team, Google" in n["text"], 25)
    print("PASS online metadata", team["text"])
    win.capture("dialog")
    win.send("key 53 27")
    for _ in range(60):
        if not any("win" in n["nodeId"] for n in get_nodes(win.binary, win.work)):
            break
        time.sleep(0.1)
    else:
        raise RuntimeError("Escape did not dismiss the dialog")
    require(win.status()["activityName"].endswith(".AppDetailActivity"), "Escape left detail")
    win.click(win.point(360, 500), right=True)
    win.find(lambda n: n["text"].startswith("Neo Store,"))
    require(win.status()["activityName"].endswith(".MainActivity"), "right click failed")
    win.capture("returned")
    print("PASS Escape and right click, zero uncaught exceptions")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--bin", type=Path, required=True, help="Production CLI for read-only status and tree")
    ap.add_argument("--driver", type=Path, required=True, help="artlet-sdl-test executable")
    ap.add_argument("--runtime-pack", type=Path, required=True)
    ap.add_argument("--apks-dir", type=Path, required=True)
    ap.add_argument("--out-dir", type=Path, required=True)
    ap.add_argument("--renderer", choices=("cpu", "gpu", "auto"), default="cpu")
    ap.add_argument("--freeform", action="store_true", help="test live orientation changes and resizing")
    ap.add_argument("--require-jit", action="store_true",
                    help="Verify compilation and native returns with a private copy of the pack")
    args = ap.parse_args()
    require(platform.system() == "Darwin" and platform.machine() == "arm64", "Darwin arm64 required")
    apks = args.apks_dir.resolve()
    apk = apks / "libchecker-foss.apk"
    require((apks / "neostore.apk").is_file(), "Missing catalog sample neostore.apk")
    print("LibChecker SHA256", hashlib.sha256(apk.read_bytes()).hexdigest())
    args.out_dir.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir="/tmp", prefix="artlet-sdl-") as td:
        work = Path(td)
        pack = args.runtime_pack.resolve()
        info = json.loads((pack / "manifest.json").read_text())
        if args.require_jit:
            pack = Path(shutil.copytree(pack, work / "jit-pack"))
            manifest = pack / "manifest.json"
            flags = info["extraVmArgs"]
            require("-Xusejit:true" in flags and "-Xint" not in flags, "JIT disabled in pack")
            flags.append("-verbose:jit")
            manifest.write_text(json.dumps(info))
        cmd = [
            args.driver.resolve(),
            "--renderer",
            args.renderer,
            "--apk",
            apk,
            "--runtime-pack",
            pack,
            "--packages-dir",
            apks,
            "--width",
            "720",
            "--height",
            "1280",
            *([] if args.freeform else ["--window-mode", "fixed"]),
            "--data-dir",
            work,
        ]
        with (work / "window.log").open("w") as log:
            proc = subprocess.Popen(
                cmd,
                cwd=work,
                stdin=subprocess.PIPE,
                stdout=log,
                stderr=subprocess.STDOUT,
                env=dict(os.environ, SDL_VIDEO_DRIVER="cocoa"),
            )
            win = Window(proc, work, args.bin.resolve(), args.out_dir)
            try:
                wait_for_ready(proc, win.binary, work, win.log, timeout_s=50)
                if args.freeform:
                    exercise_freeform(win)
                else:
                    exercise(win)
                gfx = win.status()["graphics"]
                if args.renderer == "gpu":
                    require(gfx["selected"] == gfx["activeWindowRenderer"] == "gpu"
                            and gfx["eglPlatform"] == "angle_metal" and gfx["accelerated"]
                            and gfx["publishedGpuFrames"] > 0 and not gfx["contextLosses"]
                            and not gfx["commitFailures"] and not gfx["fallbackReason"], gfx)
                    print("PASS Metal", gfx["glRenderer"], gfx["publishedGpuFrames"], "GPU frames")
                    if info.get("graphics", {}).get("windowSharing") and os.getenv("ARTLET_DISABLE_IOSURFACE") != "1":
                        require(gfx["metalPresents"] > 0 and gfx["sharedEventFrames"] > 0, gfx)
                        require(gfx["sharedMetalFrames"] == gfx["publishedGpuFrames"], gfx)
                        print("PASS IOSurface", gfx["metalPresents"], "Metal presentations", gfx["rgbaGpuFrames"],
                              "RGBA frames")
                    elif "sharedMetalFrames" in gfx:
                        require(not gfx["sharedMetalFrames"] and not gfx["metalPresents"], gfx)
                        require(gfx["rgbaGpuFrames"] == gfx["publishedGpuFrames"], gfx)
                        print("PASS GPU RGBA fallback", gfx["rgbaGpuFrames"], "frames")
                elif args.renderer == "cpu":
                    require(gfx["selected"] == gfx["activeWindowRenderer"] == "cpu", gfx)
                win.send("close")
                require(proc.wait(timeout=12) == 0, "window close failed")
                require(not (work / "artlet.sock").exists(), "control socket leaked")
                output = win.log.read_text(errors="replace")
                require("SDL3 first frame video=cocoa" in output, "no Cocoa presentation")
                if args.require_jit:
                    installs = output.count("JIT added (kind=")
                    samples = output.count("JIT return #")
                    require("JIT created" in output and installs and samples, "missing JIT execution evidence")
                    print("PASS JIT", installs, "code cache installs,", samples, "sampled returns,",
                          output.count("Failed to compile method"), "compiler rejections")
                for marker in (*APK_ERROR_MARKERS, "SDL3 window error"):
                    require(marker not in output, marker)
                print(next(line for line in output.splitlines() if "SDL3 first frame" in line))
                if "Standalone app process exited cleanly" in output:
                    print("Stopped via standalone process exit after lifecycle teardown")
                print("PASS native window close, socket cleanup, rc=0")
            except Exception:
                print(win.log.read_text(errors="replace")[-2500:])
                raise
            finally:
                if proc.poll() is None:
                    proc.terminate()
                    try:
                        proc.wait(timeout=8)
                    except subprocess.TimeoutExpired:
                        proc.kill()
                        proc.wait()
                proc.stdin.close()


if __name__ == "__main__":
    main()
