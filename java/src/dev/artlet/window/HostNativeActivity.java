package dev.artlet.window;

import android.app.Activity;
import android.os.Handler;
import android.os.Looper;
import android.view.inputmethod.InputMethodManager;

/** UI commands from ANativeActivity may originate on an engine thread. */
final class HostNativeActivity {
    private HostNativeActivity() {}

    static void post(Activity activity, int op, int value, int mask) {
        new Handler(Looper.getMainLooper()).post(() -> {
            if (activity.isDestroyed()) return;
            switch (op) {
                case 1: activity.getWindow().setFormat(value); break;
                case 2: activity.getWindow().setFlags(value, mask); break;
                case 3: activity.finish(); break;
                case 4:
                case 5:
                    InputMethodManager mgr = activity.getSystemService(InputMethodManager.class);
                    if (mgr == null) return;
                    android.view.View v = activity.getWindow().getDecorView();
                    if (op == 4) mgr.showSoftInput(v, value);
                    else mgr.hideSoftInputFromWindow(v.getWindowToken(), value);
                    break;
            }
        });
    }
}
