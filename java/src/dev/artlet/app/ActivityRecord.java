package dev.artlet.app;

import android.app.Activity;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.content.res.Configuration;
import android.os.Bundle;
import android.os.IBinder;

import dev.artlet.window.HostContext;
import dev.artlet.window.HostViewRoot;
import dev.artlet.window.HostWindowManager;

/**
 * Represents one Activity instance in Artlet's single-Task backstack.
 */
public final class ActivityRecord {
    public enum State {
        INITIALIZED,
        CREATED,
        STARTED,
        RESUMED,
        PAUSED,
        STOPPED,
        DESTROYED
    }

    public final IBinder token;
    public final int ident;
    public final String className;
    public final ActivityInfo activityInfo;

    public Intent intent;
    public Activity activity;
    public HostContext context;
    public HostWindowManager windowManager;
    public HostViewRoot viewRoot;
    public Object activityClientRecord;

    public State state = State.INITIALIZED;
    public Bundle savedState;
    public Configuration currentConfig;
    public boolean pendingConfigChange = false;
    boolean translucentTheme;
    volatile Boolean translucentOverride;

    boolean isTranslucent() {
        Boolean override = translucentOverride;
        return override != null ? override : translucentTheme;
    }

    // ActivityResult return target when launched via startActivityForResult / ActivityResultLauncher.
    public ActivityRecord resultTo;
    public String resultWho;
    public int requestCode = -1;

    public boolean finishing = false;
    public boolean hasPendingResult = false;
    public int pendingResultCode = Activity.RESULT_CANCELED;
    public Intent pendingResultData;

    public ActivityRecord(IBinder token,
                          int ident,
                          String className,
                          ActivityInfo activityInfo,
                          Intent intent) {
        this.token = token;
        this.ident = ident;
        this.className = className;
        this.activityInfo = activityInfo;
        this.intent = intent;
    }

    public String effectiveClassName() {
        return activity != null ? activity.getClass().getName() : className;
    }

    public String shortSummary() {
        String simple = effectiveClassName();
        int dot = simple.lastIndexOf('.');
        if (dot >= 0 && dot + 1 < simple.length()) {
            simple = simple.substring(dot + 1);
        }
        return simple + " [" + state.name() + "]";
    }
}
