#!/usr/bin/env python3
"""Exercise background shortcuts, local media routing and silent AudioTrack timing."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile
import time

from verify_app_component_factory import build_factory_apk, run_ctl, wait_for_socket


ACTIVITY = """package dev.artlet.factorytest;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ShortcutInfo;
import android.content.pm.ShortcutManager;
import android.graphics.Bitmap;
import android.graphics.drawable.Icon;
import android.media.AudioFormat;
import android.media.AudioManager;
import android.media.AudioTrack;
import android.media.MediaRouter;
import android.os.Bundle;
import android.widget.TextView;
import java.util.List;

public final class MainActivity extends Activity {
    static void maybeWriteReport(Context ctx) {}

    private ShortcutInfo shortcut(String id) {
        return new ShortcutInfo.Builder(this, id).setShortLabel(id)
            .setIcon(Icon.createWithBitmap(Bitmap.createBitmap(8, 8, Bitmap.Config.ARGB_8888)))
            .setIntent(new Intent(Intent.ACTION_VIEW).setClass(this, MainActivity.class)).build();
    }

    private static void check(boolean ok, String message) {
        if (!ok) throw new AssertionError(message);
    }

    private static void checkAudioClock() {
        final int rate = 48000;
        AudioTrack track = new AudioTrack(AudioManager.STREAM_MUSIC, rate,
                AudioFormat.CHANNEL_OUT_STEREO, AudioFormat.ENCODING_PCM_16BIT,
                19200, AudioTrack.MODE_STREAM);
        try {
            int capacity = track.getBufferSizeInFrames() * 4;
            byte[] pcm = new byte[capacity * 2];
            int sent = track.write(pcm, 0, pcm.length, AudioTrack.WRITE_NON_BLOCKING);
            check(sent == capacity && track.getPlaybackHeadPosition() == 0, "prebuffer");
            check(track.write(pcm, 0, 4, AudioTrack.WRITE_NON_BLOCKING) == 0, "full queue");
            long start = System.nanoTime();
            track.play();
            while (track.getPlaybackHeadPosition() < rate) {
                if (sent < rate * 4) {
                    int n = track.write(pcm, 0, Math.min(pcm.length, rate * 4 - sent),
                                        AudioTrack.WRITE_NON_BLOCKING);
                    check(n >= 0, "write");
                    sent += n;
                }
                check(System.nanoTime() - start < 3_000_000_000L, "audio clock stalled");
                android.os.SystemClock.sleep(2);
            }
            check(System.nanoTime() - start >= 950_000_000L, "silent playback ran too fast");
            track.pause();
            track.flush();
            check(track.getPlaybackHeadPosition() == 0, "flush");
        } finally {
            track.release();
        }
    }

    @Override protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        TextView view = new TextView(this);
        setContentView(view);
        new Thread(() -> {
            ShortcutManager manager = getApplicationContext().getSystemService(ShortcutManager.class);
            ShortcutInfo first = shortcut("one");
            check(manager.setDynamicShortcuts(List.of(first)), "publish");
            check(!first.isDynamic() && first.getActivity() == null, "caller object modified");
            ShortcutManager reader = (ShortcutManager) getSystemService(Context.SHORTCUT_SERVICE);
            check(reader.getDynamicShortcuts().size() == 1, "shared state");
            ShortcutInfo result = reader.getDynamicShortcuts().get(0);
            check(result.isDynamic() && getComponentName().equals(result.getActivity()), "default activity");
            check(reader.getPinnedShortcuts().isEmpty() && !reader.isRequestPinShortcutSupported(), "pin");
            check(manager.updateShortcuts(List.of(new ShortcutInfo.Builder(this, "one")
                  .setShortLabel("updated").build())), "update");
            result = reader.getDynamicShortcuts().get(0);
            check("updated".contentEquals(result.getShortLabel()) && result.getIntent() != null, "merge");
            check(manager.addDynamicShortcuts(List.of(shortcut("two"))), "add");
            reader.removeDynamicShortcuts(List.of("one"));
            manager.pushDynamicShortcut(shortcut("three"));
            List<ShortcutInfo> list = reader.getShortcuts(ShortcutManager.FLAG_MATCH_DYNAMIC);
            check(list.size() == 2 && list.get(0).getId().equals("three"), "push");
            manager.setDynamicShortcuts(List.of(shortcut("four")));
            check(reader.getDynamicShortcuts().size() == 1, "replace");
            manager.removeAllDynamicShortcuts();
            check(reader.getDynamicShortcuts().isEmpty(), "clear");
            checkAudioClock();
            runOnUiThread(() -> {
                MediaRouter router = getSystemService(MediaRouter.class);
                check(router == getSystemService(Context.MEDIA_ROUTER_SERVICE), "media service");
                MediaRouter.RouteInfo route = router.getSelectedRoute(MediaRouter.ROUTE_TYPE_LIVE_AUDIO);
                check(route != null && route.isEnabled() && route == router.getDefaultRoute(), "audio route");
                check(route.getName() != null && route.getPlaybackType() == MediaRouter.RouteInfo.PLAYBACK_TYPE_LOCAL,
                      "local output");
                view.setText("SERVICES_OK");
            });
        }).start();
    }
}
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin", required=True)
    parser.add_argument("--runtime-pack", required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="artlet-playback-", dir="/tmp") as tmp:
        work = Path(tmp).resolve()
        apk = build_factory_apk(work, None, False, main_activity=ACTIVITY)
        data = work / "data"
        data.mkdir()
        with (work / "log").open("w+") as log:
            proc = subprocess.Popen([args.bin, "--headless", "--apk", apk, "--data-dir", data,
                                     "--runtime-pack", args.runtime_pack], env=dict(os.environ, ARTLET_AUDIO="off"),
                                    stdout=log, stderr=subprocess.STDOUT)
            try:
                wait_for_socket(data, proc)
                deadline = time.monotonic() + 15
                while time.monotonic() < deadline and proc.poll() is None:
                    if run_ctl(args.bin, data, "status")["uncaughtErrorCount"]:
                        break
                    if any(n["text"] == "SERVICES_OK" for n in run_ctl(args.bin, data, "tree")["tree"]):
                        print("PASS dynamic shortcuts, local media route and silent audio timing")
                        return
                    time.sleep(0.1)
                raise AssertionError("Playback service checks did not complete")
            except Exception:
                log.seek(0)
                print(log.read()[-3200:])
                raise
            finally:
                if proc.poll() is None:
                    try:
                        run_ctl(args.bin, data, "stop")
                        proc.wait(timeout=10)
                    finally:
                        if proc.poll() is None:
                            proc.kill()
                            proc.wait()


if __name__ == "__main__":
    main()
