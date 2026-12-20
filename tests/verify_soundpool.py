#!/usr/bin/env python3
"""Exercise framework SoundPool with an APK resource, asynchronous events and mixer controls."""

import argparse
import math
import os
from pathlib import Path
import re
import struct
import subprocess
import tempfile
import time
import wave
import zipfile

from verify_app_component_factory import MANIFEST_XML, build_factory_apk, find_sdk_tools, run_ctl, wait_for_socket


ACTIVITY = """package dev.artlet.factorytest;

import android.app.Activity;
import android.content.Context;
import android.content.res.AssetFileDescriptor;
import android.media.AudioManager;
import android.media.SoundPool;
import android.os.Bundle;
import android.os.Looper;
import android.widget.TextView;

public final class MainActivity extends Activity {
    static void maybeWriteReport(Context ctx) {}
    private final SoundPool pool = new SoundPool(1, AudioManager.STREAM_MUSIC, 0);
    private int good, bad, events;
    private TextView result;

    static void check(boolean ok, String label) {
        if (!ok) throw new AssertionError(label);
    }

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        result = new TextView(this);
        setContentView(result);
        int res = getResources().getIdentifier("tone", "raw", getPackageName());
        pool.setOnLoadCompleteListener(this::loaded);
        good = pool.load(this, res, 1);
        try (AssetFileDescriptor afd = getResources().openRawResourceFd(res)) {
            check(afd.getStartOffset() > 0, "expected resource inside APK");
            bad = pool.load(afd.getFileDescriptor(), afd.getStartOffset(), 8, 1);
            check(pool.load(afd.getFileDescriptor(), -1, 10, 1) == 0, "negative offset");
        } catch (java.io.IOException e) {
            throw new AssertionError(e);
        }
        check(good > 0 && bad > 0 && good != bad, "sample IDs");
    }

    private void loaded(SoundPool sender, int id, int status) {
        check(sender == pool && Looper.myLooper() == Looper.getMainLooper(), "handler");
        check((id == good && status == 0) || (id == bad && status != 0), "decode " + id + "/" + status);
        if (++events != 2) return;
        check(pool.play(bad, 1, 1, 0, 0, 1) == 0, "invalid sample");
        int first = pool.play(good, 1, 1, 2, -1, 1);
        check(first > 0 && pool.play(good, 1, 1, 1, 0, 1) == 0, "priority");
        pool.pause(first);
        pool.autoPause();
        pool.autoResume();
        pool.resume(first);
        pool.setPriority(first, 0);
        int next = pool.play(good, .5f, .4f, 1, -1, 1);
        check(next > 0 && next != first, "stream replacement");
        pool.stop(first);
        pool.setVolume(next, .25f, .5f);
        pool.setRate(next, 1.25f);
        pool.setLoop(next, -1);
        pool.autoPause();
        pool.autoResume();
        result.postDelayed(() -> {
            pool.stop(next);
            check(pool.unload(good) && !pool.unload(good), "unload");
            check(pool.play(good, 1, 1, 0, 0, 1) == 0, "stale sample");
            pool.release();
            pool.release();
            check(pool.play(good, 1, 1, 0, 0, 1) == 0, "released");
            SoundPool other = new SoundPool.Builder().setMaxStreams(2).build();
            other.load(this, getResources().getIdentifier("tone", "raw", getPackageName()), 1);
            other.release();
            result.setText("SOUNDPOOL_OK");
        }, 450);
    }
}
"""


def build_probe(work):
    manifest = MANIFEST_XML.replace('targetSdkVersion="35"', 'targetSdkVersion="30"')
    apk = build_factory_apk(work, None, False, manifest=manifest, main_activity=ACTIVITY)
    jar, aapt, _ = find_sdk_tools()
    raw = work / "res/raw"
    raw.mkdir(parents=True)
    with wave.open(str(raw / "tone.wav"), "wb") as wav:
        wav.setparams((1, 2, 16000, 0, "NONE", "NONE"))
        wav.writeframes(b"".join(struct.pack("<h", int(9000 * math.sin(i * math.pi / 20)))
                                 for i in range(1600)))
    resources = work / "compiled.zip"
    subprocess.run([aapt, "compile", "--dir", work / "res", "-o", resources], check=True)
    subprocess.run([aapt, "link", "-o", apk, "-I", jar, "--manifest", work / "AndroidManifest.xml",
                    "-0", "wav", resources], check=True)
    with zipfile.ZipFile(apk, "a") as archive:
        archive.write(work / "dex/classes.dex", "classes.dex")
    return apk


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin", required=True)
    parser.add_argument("--runtime-pack", required=True)
    parser.add_argument("--sdl", action="store_true", help="Also verify SDL dummy device postmix output")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="artlet-pool-", dir="/tmp") as tmp:
        work = Path(tmp).resolve()
        apk = build_probe(work)
        data = work / "data"
        data.mkdir()
        command = [args.bin, "--headless", "--apk", apk, "--runtime-pack", args.runtime_pack,
                   "--data-dir", data]
        env = os.environ.copy()
        if args.sdl:
            command.extend(["--audio", "sdl"])
            env.update(SDL_AUDIO_DRIVER="dummy", ARTLET_TRACE_AUDIO="1")
        with (work / "log").open("w+") as log:
            proc = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT, env=env)
            try:
                wait_for_socket(data, proc)
                deadline = time.monotonic() + 8
                while time.monotonic() < deadline:
                    tree = run_ctl(args.bin, data, "tree")["tree"]
                    if any(n["text"] == "SOUNDPOOL_OK" for n in tree):
                        break
                    time.sleep(.1)
                else:
                    raise AssertionError("SoundPool probe timed out")
                run_ctl(args.bin, data, "stop")
                if proc.wait(timeout=10):
                    raise AssertionError("SoundPool teardown failed")
                log.seek(0)
                if args.sdl and not re.search(r"nonSilentSamples=[1-9]", log.read()):
                    raise AssertionError("no non-silent samples in SDL postmix")
            except Exception:
                log.seek(0)
                print(log.read()[-5000:])
                raise
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait()
        print("PASS SoundPool APK load, callbacks, priority, playback and release")


if __name__ == "__main__":
    main()
