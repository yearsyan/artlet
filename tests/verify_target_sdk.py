#!/usr/bin/env python3
"""Check Android's PendingIntent and component callback boundaries using real APKs."""

import argparse
from pathlib import Path
import subprocess
import tempfile
import time

from verify_app_component_factory import MANIFEST_XML, build_factory_apk, run_ctl, wait_for_socket


ACTIVITY = """package dev.artlet.factorytest;

import android.app.Activity;
import android.app.PendingIntent;
import android.content.ComponentCallbacks;
import android.content.Context;
import android.content.Intent;
import android.content.res.Configuration;
import android.os.Bundle;
import android.os.UserHandle;

public final class MainActivity extends Activity {
    static void maybeWriteReport(Context context) {}
    private int calls;
    private final ComponentCallbacks callbacks = new ComponentCallbacks() {
        public void onConfigurationChanged(Configuration config) {}
        public void onLowMemory() { calls++; }
    };

    private void checkIntent(int flags, boolean expectRejection) {
        Intent intent = new Intent("dev.artlet.TEST").setPackage(getPackageName());
        try {
            PendingIntent.getBroadcast(this, 1, intent, flags).cancel();
            if (expectRejection) throw new AssertionError("Unexpected success for flags " + flags);
        } catch (IllegalArgumentException ex) {
            if (!expectRejection) throw ex;
        }
    }

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        int sdk = getApplicationInfo().targetSdkVersion;
        checkIntent(0, sdk >= 31);
        checkIntent(PendingIntent.FLAG_IMMUTABLE, false);
        checkIntent(PendingIntent.FLAG_MUTABLE | PendingIntent.FLAG_IMMUTABLE, true);

        try {
            Class<?> compat = Class.forName("android.app.compat.CompatChanges");
            long change = 160794467L;  // PENDING_INTENT_EXPLICIT_MUTABILITY_REQUIRED
            boolean uid = (boolean) compat.getMethod("isChangeEnabled", long.class, int.class)
                    .invoke(null, change, getApplicationInfo().uid);
            boolean pkg = (boolean) compat.getMethod("isChangeEnabled", long.class,
                    String.class, UserHandle.class).invoke(null, change, getPackageName(),
                    android.os.Process.myUserHandle());
            if (uid != (sdk >= 31) || pkg != uid) throw new AssertionError("IPC change state");
        } catch (ReflectiveOperationException ex) {
            throw new AssertionError(ex);
        }

        unregisterComponentCallbacks(callbacks);
        registerComponentCallbacks(callbacks);
        getApplication().onLowMemory();
        if (calls != (sdk < 33 ? 1 : 0)) throw new AssertionError("Application callback");
        onLowMemory();
        if (calls != 1) throw new AssertionError("Activity callback");
        unregisterComponentCallbacks(callbacks);
        getApplication().onLowMemory();
        onLowMemory();
        if (calls != 1) throw new AssertionError("Stale callback");
        android.widget.TextView result = new android.widget.TextView(this);
        result.setText("TARGET_SDK_OK=" + sdk);
        setContentView(result);
    }
}
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin", required=True)
    parser.add_argument("--runtime-pack", required=True)
    args = parser.parse_args()
    for sdk in (30, 31, 33):
        with tempfile.TemporaryDirectory(prefix="artlet-sdk-", dir="/tmp") as tmp:
            work = Path(tmp).resolve()
            manifest = MANIFEST_XML.replace('targetSdkVersion="35"', f'targetSdkVersion="{sdk}"')
            apk = build_factory_apk(work, None, False, manifest=manifest, main_activity=ACTIVITY)
            data = work / "data"
            data.mkdir()
            with (work / "log").open("w+") as log:
                proc = subprocess.Popen(
                    [args.bin, "--headless", "--apk", apk, "--runtime-pack", args.runtime_pack,
                     "--data-dir", data], stdout=log, stderr=subprocess.STDOUT,
                )
                try:
                    wait_for_socket(data, proc)
                    deadline = time.monotonic() + 5
                    while time.monotonic() < deadline:
                        tree = run_ctl(args.bin, data, "tree")["tree"]
                        if any(n["text"] == f"TARGET_SDK_OK={sdk}" for n in tree):
                            break
                        time.sleep(0.1)
                    else:
                        raise AssertionError(f"target SDK {sdk} checks did not complete")
                    run_ctl(args.bin, data, "stop")
                    if proc.wait(timeout=8):
                        raise AssertionError(f"target SDK {sdk} failed during shutdown")
                except Exception:
                    log.seek(0)
                    print(log.read()[-4500:])
                    raise
                finally:
                    if proc.poll() is None:
                        proc.kill()
                        proc.wait()
            print(f"PASS target SDK {sdk}", flush=True)


if __name__ == "__main__":
    main()
