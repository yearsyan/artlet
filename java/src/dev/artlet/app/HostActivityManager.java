package dev.artlet.app;

import android.app.Activity;
import android.app.ActivityManager;
import android.app.Application;
import android.app.Instrumentation;
import android.app.TaskInfo;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.content.pm.ApplicationInfo;
import android.content.pm.ResolveInfo;
import android.content.res.Configuration;
import android.content.res.TypedArray;
import android.content.res.Resources;
import android.os.Bundle;
import android.os.IBinder;
import android.os.SystemClock;
import android.util.DisplayMetrics;
import android.view.Display;
import android.view.View;
import android.view.Window;
import android.view.WindowManager;

import dev.artlet.bootstrap.ApkManifestParser;
import dev.artlet.bootstrap.ArtletBootstrap;
import dev.artlet.bootstrap.NativeBridge;
import dev.artlet.services.HostServiceRegistry;
import dev.artlet.services.TelemetryLog;
import dev.artlet.window.HostContext;
import dev.artlet.window.HostViewRoot;
import dev.artlet.window.HostWindowManager;

import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * Single-process, single-Task Activity backstack manager for Artlet.
 * Drives genuine Android 17 Activity lifecycle transitions:
 *   - startActivity() / startActivityForResult() / AndroidX ActivityResultLauncher
 *   - finish() + ActivityResult delivery to caller
 *   - onPause / onStop / onRestart / onStart / onResume / onDestroy
 *   - Back navigation popping the Task stack while preserving underlying Activity state
 *   - Activity.recreate() with onSaveInstanceState / onRestoreInstanceState + NonConfigurationInstances
 */
public final class HostActivityManager implements HostServiceRegistry.ActivityManagerBridge {
    private static final int START_SUCCESS = 0;
    private static final int START_CLASS_NOT_FOUND = -92;

    // Public Configuration diff bits that trigger Activity relaunch unless declared in
    // android:configChanges. Hidden CONFIG_WINDOW_CONFIGURATION (0x20000000) is excluded,
    // matching AOSP ActivityRecord.shouldRelaunchLocked().
    private static final int RELAUNCHABLE_CONFIG_MASK =
            ActivityInfo.CONFIG_MCC
            | ActivityInfo.CONFIG_MNC
            | ActivityInfo.CONFIG_LOCALE
            | ActivityInfo.CONFIG_TOUCHSCREEN
            | ActivityInfo.CONFIG_KEYBOARD
            | ActivityInfo.CONFIG_KEYBOARD_HIDDEN
            | ActivityInfo.CONFIG_NAVIGATION
            | ActivityInfo.CONFIG_ORIENTATION
            | ActivityInfo.CONFIG_SCREEN_LAYOUT
            | ActivityInfo.CONFIG_UI_MODE
            | ActivityInfo.CONFIG_SCREEN_SIZE
            | ActivityInfo.CONFIG_SMALLEST_SCREEN_SIZE
            | ActivityInfo.CONFIG_DENSITY
            | ActivityInfo.CONFIG_LAYOUT_DIRECTION
            | ActivityInfo.CONFIG_FONT_SCALE
            | ActivityInfo.CONFIG_COLOR_MODE;

    private final ArtletProcess mProcess;
    private final List<ActivityRecord> mTaskStack = new ArrayList<>();
    private final Map<IBinder, ActivityRecord> mRecordsByToken = new HashMap<>();
    private final AtomicInteger mIdentSeq = new AtomicInteger(1);

    public HostActivityManager(ArtletProcess process) {
        mProcess = process;
    }

    public synchronized ActivityRecord getTopRecord() {
        if (mTaskStack.isEmpty()) return null;
        return mTaskStack.get(mTaskStack.size() - 1);
    }

    public synchronized int getStackSize() {
        return mTaskStack.size();
    }

    public void dispatchTrimMemory(int level) {
        if (mProcess.application != null) {
            try {
                mProcess.application.onTrimMemory(level);
            } catch (Throwable ignored) {
            }
            if (level >= android.content.ComponentCallbacks2.TRIM_MEMORY_RUNNING_CRITICAL) {
                try {
                    mProcess.application.onLowMemory();
                } catch (Throwable ignored) {
                }
            }
        }
        List<ActivityRecord> snapshot;
        synchronized (this) {
            snapshot = new ArrayList<>(mTaskStack);
        }
        for (ActivityRecord r : snapshot) {
            if (r == null || r.activity == null || r.state == ActivityRecord.State.DESTROYED) {
                continue;
            }
            try {
                r.activity.onTrimMemory(level);
            } catch (Throwable ignored) {
            }
            if (level >= android.content.ComponentCallbacks2.TRIM_MEMORY_RUNNING_CRITICAL) {
                try {
                    r.activity.onLowMemory();
                } catch (Throwable ignored) {
                }
            }
        }
    }

    @Override
    public boolean stopServiceToken(ComponentName name, IBinder token, int startId) {
        return token != null && mProcess.serviceBindings.stop(name, token, startId);
    }

    @Override
    public synchronized boolean isForeground() {
        ActivityRecord top = getTopRecord();
        return top != null && top.state == ActivityRecord.State.RESUMED;
    }

    public synchronized String getBackstackJson() {
        StringBuilder sb = new StringBuilder();
        sb.append('[');
        for (int i = 0; i < mTaskStack.size(); i++) {
            if (i > 0) sb.append(',');
            ActivityRecord r = mTaskStack.get(i);
            sb.append('"');
            appendJsonEscaped(sb, r.shortSummary());
            sb.append('"');
        }
        sb.append(']');
        return sb.toString();
    }

    /**
     * Launches the initial root Activity synchronously on the main Looper thread during boot.
     */
    public ActivityRecord launchInitialActivity(String className, Intent intent) throws Exception {
        ActivityRecord record = createRecord(className, intent, null, null, -1);
        instantiateAndAttach(record, null);

        synchronized (this) {
            mTaskStack.add(record);
            mRecordsByToken.put(record.token, record);
        }
        registerInActivityThread(record);

        NativeBridge.markStartup("activity_attached");
        performCreate(record.activity, null);
        NativeBridge.markStartup("activity_created");
        record.state = ActivityRecord.State.CREATED;
        startAfterCreate(record);
        NativeBridge.markStartup("activity_started");
        performResume(record.activity);
        record.state = ActivityRecord.State.RESUMED;
        NativeBridge.markStartup("activity_resumed");

        attachActivityViewRoot(record, /*active=*/true);
        syncActivityClientRecordState(record);
        notifyNativeActivityChanged();
        NativeBridge.markStartup("root_attached");

        if (record.viewRoot != null) {
            HostViewRoot.TraversalOutcome outcome =
                    record.viewRoot.performTraversalsNow(
                            ArtletBootstrap.getCompletedInputSeq(),
                            true,
                            NativeBridge.FRAME_CAUSE_ACTIVITY_TRANSITION);
            if (outcome == HostViewRoot.TraversalOutcome.FAILED
                    || outcome == HostViewRoot.TraversalOutcome.INACTIVE) {
                throw new IllegalStateException(
                        "Initial foreground frame commit failed for " + record.className + " (" + outcome + ")");
            }
        }
        return record;
    }

    // ---- HostServiceRegistry.ActivityManagerBridge implementation ----

    @Override
    public int startActivity(IBinder resultToToken,
                             String resultWho,
                             Intent intent,
                             int requestCode) {
        if (mProcess.deviceState.applicationOnly || intent == null) {
            return START_CLASS_NOT_FOUND;
        }
        final String targetClass = resolveTargetActivityClass(intent);
        if (targetClass == null || targetClass.isEmpty()) {
            if (dev.artlet.services.HostDocumentsProvider.isSystemPickerIntent(intent)) {
                TelemetryLog.record(TelemetryLog.Tier.HANDLED, "HostActivityManager.startActivity", "systemPicker");
                final Intent pickerIntent = new Intent(intent);
                Thread worker = new Thread(() -> {
                    dev.artlet.services.HostDocumentsProvider.PickerOutcome outcome =
                            dev.artlet.services.HostDocumentsProvider.handlePickerIntent(pickerIntent);
                    if (outcome != null && outcome.browseIntent != null) {
                        String picker = dev.artlet.services.HostDocumentPicker.class.getName();
                        Intent browse = outcome.browseIntent.setClassName(mProcess.deviceState.packageName, picker);
                        mProcess.mainHandler.post(() -> {
                            synchronized (this) {
                                ActivityRecord caller = mRecordsByToken.get(resultToToken);
                                if (resultToToken != null && (caller == null || caller.finishing)) return;
                            }
                            performStartActivityOnMain(resultToToken, resultWho, picker, browse, requestCode);
                        });
                    } else if (outcome != null && resultToToken != null && requestCode >= 0) {
                        sendActivityResult(resultToToken, resultWho, requestCode,
                                outcome.resultCode, outcome.resultData);
                    }
                }, "artlet-saf-picker");
                worker.setDaemon(true);
                worker.start();
                return START_SUCCESS;
            }
            TelemetryLog.record(TelemetryLog.Tier.MISSING_SERVICE, "HostActivityManager.startActivity",
                    intent.getComponent() == null ? "unresolvedImplicit" : "unresolvedExplicit");
            return START_CLASS_NOT_FOUND;
        }
        try {
            mProcess.appClassLoader.loadClass(targetClass);
        } catch (ClassNotFoundException e) {
            TelemetryLog.record(TelemetryLog.Tier.MISSING_SERVICE, "HostActivityManager.startActivity",
                    "classNotFound");
            return START_CLASS_NOT_FOUND;
        }

        TelemetryLog.record(TelemetryLog.Tier.HANDLED, "HostActivityManager.startActivity", "resolved");
        final Intent intentCopy = new Intent(intent);
        if (intentCopy.getComponent() == null) {
            intentCopy.setComponent(new ComponentName(mProcess.deviceState.packageName, targetClass));
        }

        mProcess.mainHandler.post(() -> performStartActivityOnMain(
                resultToToken, resultWho, targetClass, intentCopy, requestCode));
        return START_SUCCESS;
    }

    @Override
    public HostContext applicationContext() {
        return mProcess.applicationContext;
    }

    @Override
    public boolean sendActivityResult(IBinder token, String who, int requestCode, int resultCode, Intent data) {
        synchronized (this) {
            ActivityRecord target = mRecordsByToken.get(token);
            if (target == null || target.finishing) return false;
        }
        return mProcess.mainHandler.post(() -> {
            ActivityRecord target;
            synchronized (this) {
                target = mRecordsByToken.get(token);
                if (target == null || target.finishing) return;
            }
            try {
                dispatchActivityResult(target.activity, who, requestCode, resultCode, data);
            } catch (Throwable error) {
                ArtletBootstrap.reportUncaughtError("onActivityResult:" + target.className, error);
            }
        });
    }

    @Override
    public void startActivityFromContext(Intent intent) {
        ActivityRecord top = getTopRecord();
        IBinder callerToken = top != null ? top.token : null;
        startActivity(callerToken, null, intent, -1);
    }

    @Override
    public boolean finishActivity(IBinder token, int resultCode, Intent resultData) {
        final ActivityRecord record;
        synchronized (this) {
            record = mRecordsByToken.get(token);
            if (record == null || record.finishing || record.state == ActivityRecord.State.DESTROYED) {
                return false;
            }
            record.finishing = true;
            record.hasPendingResult = true;
            record.pendingResultCode = resultCode;
            record.pendingResultData = resultData != null ? new Intent(resultData) : null;
        }
        mProcess.mainHandler.post(() -> performFinishActivityOnMain(record));
        return true;
    }

    @Override
    public void onBackPressed(IBinder token, Object requestFinishCallback) {
        final ActivityRecord record;
        final int size;
        synchronized (this) {
            record = mRecordsByToken.get(token);
            size = mTaskStack.size();
        }
        if (record == null || record.finishing) {
            return;
        }
        // In single-Task mode, Back pops non-root Activities cleanly; root Activity stays alive.
        if (size > 1) {
            if (requestFinishCallback != null) {
                try {
                    Method rf = requestFinishCallback.getClass().getMethod("requestFinish");
                    rf.setAccessible(true);
                    rf.invoke(requestFinishCallback);
                    return;
                } catch (Throwable ignored) {
                    // Fall through to direct finishActivity.
                }
            }
            finishActivity(token, Activity.RESULT_CANCELED, null);
        }
    }

    @Override
    public synchronized boolean setTranslucent(IBinder token, boolean translucent) {
        ActivityRecord record = mRecordsByToken.get(token);
        if (record == null || record.finishing || record.isTranslucent() == translucent) return false;
        record.translucentOverride = translucent;
        // Activity can call this while being launched. Never run lifecycle methods reentrantly.
        mProcess.mainHandler.post(() -> {
            synchronized (this) {
                if (mRecordsByToken.get(token) != record || record.finishing
                        || record.isTranslucent() != translucent) return;
            }
            try {
                reconcileVisibleStack(null);
                notifyNativeActivityChanged();
                ActivityRecord top = getTopRecord();
                if (top == null || top.viewRoot == null) return;
                if (translucent) {
                    Activity activity = record.activity;
                    top.viewRoot.getDecorView().getViewTreeObserver().registerFrameCommitCallback(() -> {
                        if (record.activity != activity || record.finishing || !record.isTranslucent()) return;
                        try {
                            Method complete = Activity.class.getDeclaredMethod(
                                    "onTranslucentConversionComplete", boolean.class);
                            complete.setAccessible(true);
                            complete.invoke(activity, true);
                        } catch (ReflectiveOperationException e) {
                            ArtletBootstrap.reportUncaughtError("translucentCallback:" + record.className, e);
                        }
                    });
                }
                top.viewRoot.scheduleTraversals();
            } catch (Throwable t) {
                ArtletBootstrap.reportUncaughtError("setTranslucent:" + record.className, t);
            }
        });
        return true;
    }

    @Override
    public synchronized boolean isTopOfTask(IBinder token) {
        ActivityRecord top = getTopRecord();
        return top != null && top.token == token;
    }

    @Override
    public synchronized int getTaskForActivity(IBinder token, boolean onlyRoot) {
        if (token == null || mTaskStack.isEmpty()) return -1;
        if (onlyRoot) {
            return mTaskStack.get(0).token == token ? 1 : -1;
        }
        for (ActivityRecord r : mTaskStack) {
            if (r.token == token) return 1;
        }
        return -1;
    }

    @Override
    public synchronized ActivityManager.RecentTaskInfo getRecentTaskInfo() {
        if (mTaskStack.isEmpty()) return null;
        ActivityRecord root = mTaskStack.get(0);
        ActivityRecord top = mTaskStack.get(mTaskStack.size() - 1);
        ActivityManager.RecentTaskInfo info = new ActivityManager.RecentTaskInfo();
        info.id = 1;
        info.persistentId = 1;
        info.affiliatedTaskId = 1;
        populateTaskInfo(info, root, top, mTaskStack.size(), /*keepIntentExtra=*/true);
        return info;
    }

    @Override
    public synchronized ActivityManager.RunningTaskInfo getRunningTaskInfo(boolean keepIntentExtra) {
        if (mTaskStack.isEmpty()) return null;
        ActivityRecord root = mTaskStack.get(0);
        ActivityRecord top = mTaskStack.get(mTaskStack.size() - 1);
        int runningCount = 0;
        for (ActivityRecord r : mTaskStack) {
            if (!r.finishing && r.state != ActivityRecord.State.DESTROYED) {
                runningCount++;
            }
        }
        ActivityManager.RunningTaskInfo info = new ActivityManager.RunningTaskInfo();
        info.id = 1;
        info.numRunning = runningCount;
        populateTaskInfo(info, root, top, mTaskStack.size(), keepIntentExtra);
        return info;
    }

    @Override
    public void finishTask() {
        List<IBinder> tokens = new ArrayList<>();
        synchronized (this) {
            for (int i = mTaskStack.size() - 1; i >= 0; i--) {
                ActivityRecord r = mTaskStack.get(i);
                if (!r.finishing && r.state != ActivityRecord.State.DESTROYED) {
                    tokens.add(r.token);
                }
            }
        }
        for (IBinder token : tokens) {
            finishActivity(token, Activity.RESULT_CANCELED, null);
        }
    }

    private void populateTaskInfo(TaskInfo info,
                                  ActivityRecord root,
                                  ActivityRecord top,
                                  int stackSize,
                                  boolean keepIntentExtra) {
        String pkg = mProcess.deviceState.packageName;
        ComponentName baseComp = new ComponentName(pkg, root.effectiveClassName());
        ComponentName topComp = new ComponentName(pkg, top.effectiveClassName());
        Intent baseIntent = root.intent != null
                ? new Intent(root.intent)
                : new Intent(Intent.ACTION_MAIN).setComponent(baseComp);
        if (!keepIntentExtra) {
            baseIntent.replaceExtras((Bundle) null);
        }
        boolean focused = top.state == ActivityRecord.State.RESUMED;
        boolean visible = focused || top.state == ActivityRecord.State.PAUSED;

        info.taskId = 1;
        info.numActivities = stackSize;
        info.isRunning = true;
        info.baseIntent = baseIntent;
        info.baseActivity = baseComp;
        info.origActivity = baseComp;
        info.topActivity = topComp;

        setFieldIfPresent(TaskInfo.class, info, "realActivity", baseComp);
        setFieldIfPresent(TaskInfo.class, info, "topActivityInfo", top.activityInfo);
        setFieldIfPresent(TaskInfo.class, info, "displayId", Display.DEFAULT_DISPLAY);
        setFieldIfPresent(TaskInfo.class, info, "userId", 0);
        setFieldIfPresent(TaskInfo.class, info, "isVisible", visible);
        setFieldIfPresent(TaskInfo.class, info, "isVisibleRequested", visible);
        setFieldIfPresent(TaskInfo.class, info, "isFocused", focused);
        setFieldIfPresent(TaskInfo.class, info, "isResizeable", mProcess.deviceState.freeformMode);
        setFieldIfPresent(TaskInfo.class, info, "supportsMultiWindow", mProcess.deviceState.freeformMode);
        setFieldIfPresent(TaskInfo.class, info, "lastActiveTime", SystemClock.uptimeMillis());
        try {
            Field cfgField = TaskInfo.class.getDeclaredField("configuration");
            cfgField.setAccessible(true);
            Object cfgObj = cfgField.get(info);
            if (cfgObj instanceof Configuration) {
                ((Configuration) cfgObj).setTo(mProcess.configuration);
            }
        } catch (Throwable ignored) {
            // Optional across Android versions.
        }
    }

    /**
     * Called on main Looper when Activity.recreate() triggers ActivityThread H.RELAUNCH_ACTIVITY.
     */
    public void recreateActivity(IBinder token) {
        final ActivityRecord record;
        final boolean wasTop;
        synchronized (this) {
            record = mRecordsByToken.get(token);
            if (record == null || record.finishing || record.state == ActivityRecord.State.DESTROYED) {
                return;
            }
            wasTop = (getTopRecord() == record);
        }

        try {
            relaunchToStarted(record, wasTop);
            reconcileVisibleStack(null);
            notifyNativeActivityChanged();

            if (!wasTop) {
                ActivityRecord top = getTopRecord();
                if (top != null && top.viewRoot != null) top.viewRoot.scheduleTraversals();
            } else if (record.viewRoot != null) {
                long seq = Math.max(ArtletBootstrap.getCompletedInputSeq(),
                        record.viewRoot.getLastCommittedInputSeq());
                HostViewRoot.TraversalOutcome outcome = record.viewRoot.performTraversalsNow(
                        seq, true, NativeBridge.FRAME_CAUSE_ACTIVITY_TRANSITION);
                if (outcome == HostViewRoot.TraversalOutcome.FAILED
                        || outcome == HostViewRoot.TraversalOutcome.INACTIVE) {
                    throw new IllegalStateException(
                            "Recreated foreground frame commit failed for " + record.className + " (" + outcome + ")");
                }
            }
        } catch (Throwable t) {
            ArtletBootstrap.reportUncaughtError("recreate:" + record.className, t);
        }
    }

    /**
     * Applies an Android Freeform display/configuration change on the main Looper thread:
     *   1. Updates DeviceState, process Configuration, Resources, DisplayManager, and Application.
     *   2. Marks background STOPPED Activities for deferred config reconciliation on resume.
     *   3. For each visible Activity, inspects Configuration.diff() against ActivityInfo.configChanges:
     *        - All changed bits handled -> in-place resize + Activity.onConfigurationChanged() + View/Compose dispatch.
     *        - Any unhandled bit -> genuine Activity recreate() retaining ViewModelStore + savedInstanceState.
     *
     * @return "unchanged", "in_place", or "recreated"
     */
    public String applyDisplayConfigurationChange(int newWidth,
                                                  int newHeight,
                                                  int newDpi,
                                                  boolean enableFreeform,
                                                  boolean forceImmediateCommit,
                                                  long inputSeq) {
        boolean changed = mProcess.deviceState.updateDisplay(
                newWidth, newHeight, newDpi, enableFreeform);
        ActivityRecord top = getTopRecord();
        if (!changed && (top == null || !top.pendingConfigChange)) {
            notifyNativeDisplayChanged();
            return "unchanged";
        }

        DisplayMetrics newDm = mProcess.deviceState.createDisplayMetrics();
        Configuration newCfg = mProcess.deviceState.createConfiguration();
        mProcess.configuration.setTo(newCfg);
        applyGlobalConfigurationUpdate(newCfg, newDm);

        synchronized (this) {
            for (ActivityRecord record : mTaskStack) record.pendingConfigChange = true;
        }
        Activity previous = top != null ? top.activity : null;
        try {
            // Reconcile before presenting, so an exposed underlay is never drawn at the old size.
            reconcileVisibleStack(null);
        } catch (Exception e) {
            throw new IllegalStateException("Failed to resize visible Activity stack", e);
        }
        boolean recreated = top != null && previous != top.activity;
        if (top != null && top.viewRoot != null) {
            long seq = Math.max(inputSeq, Math.max(ArtletBootstrap.getCompletedInputSeq(),
                    top.viewRoot.getLastCommittedInputSeq()));
            top.viewRoot.syncPendingInputSeq(seq);
            if (forceImmediateCommit || recreated) {
                // Let Compose process LocalConfiguration recomposition before committing.
                dev.artlet.window.HostVsyncScheduler.pumpPendingVsync();
                HostViewRoot.TraversalOutcome outcome = top.viewRoot.performTraversalsNow(
                        seq, true, NativeBridge.FRAME_CAUSE_ACTIVITY_TRANSITION);
                if (outcome == HostViewRoot.TraversalOutcome.FAILED
                        || outcome == HostViewRoot.TraversalOutcome.INACTIVE) {
                    throw new IllegalStateException(
                            "Resized foreground frame commit failed for " + top.className + " (" + outcome + ")");
                }
            } else {
                top.viewRoot.scheduleTraversals();
            }
        }
        notifyNativeActivityChanged();
        return recreated ? "recreated" : "in_place";
    }

    private void applyActivityConfiguration(ActivityRecord record, boolean foreground) throws Exception {
        record.pendingConfigChange = false;
        Configuration config = new Configuration(mProcess.configuration);
        int diff = record.currentConfig != null ? record.currentConfig.diff(config)
                : (ActivityInfo.CONFIG_SCREEN_SIZE | ActivityInfo.CONFIG_SMALLEST_SCREEN_SIZE);
        if ((diff & RELAUNCHABLE_CONFIG_MASK & ~getActivityRealConfigChanges(record.activityInfo)) != 0) {
            relaunchToStarted(record, foreground);
            return;
        }
        record.currentConfig = config;
        syncActivityConfigurationFields(record, config, mProcess.deviceState.createDisplayMetrics());
        if (record.viewRoot != null) {
            record.viewRoot.resizeSurface(mProcess.deviceState.widthPx, mProcess.deviceState.heightPx);
        }
        if (record.activity.isInMultiWindowMode() != mProcess.deviceState.freeformMode) {
            dispatchMultiWindowModeChanged(record.activity, mProcess.deviceState.freeformMode,
                    new Configuration(config));
        }
        performConfigurationChanged(record.activity, new Configuration(config));
        if (record.viewRoot != null) {
            record.viewRoot.dispatchConfigurationChangedAndRelayout(new Configuration(config));
        }
    }

    public boolean doesTopActivityHandleResizeInPlace() {
        return handlesResizeInPlace(getTopRecord());
    }

    public void notifyNativeDisplayChanged() {
        try {
            NativeBridge.nativeOnDisplayChanged(
                    mProcess.deviceState.widthPx,
                    mProcess.deviceState.heightPx,
                    mProcess.deviceState.densityDpi,
                    mProcess.deviceState.freeformMode,
                    doesTopActivityHandleResizeInPlace());
        } catch (Throwable ignored) {
            // Standalone Java tests without NativeBridge.
        }
    }

    @SuppressWarnings("deprecation")
    private void applyGlobalConfigurationUpdate(Configuration newCfg, DisplayMetrics newDm) {
        mProcess.resources.updateConfiguration(newCfg, newDm);
        try {
            Resources.getSystem().updateConfiguration(newCfg, newDm);
        } catch (Throwable ignored) {
            // Best-effort system Resources sync.
        }
        mProcess.applicationContext.refreshDisplayInfoBestEffort();
        HostServiceRegistry.updateDisplayGeometry(mProcess.deviceState);

        if (mProcess.activityThread != null) {
            Class<?> atCls = mProcess.activityThread.getClass();
            setFieldIfPresent(atCls, mProcess.activityThread, "mConfiguration", new Configuration(newCfg));
            setFieldIfPresent(atCls, mProcess.activityThread, "mCompatConfiguration", new Configuration(newCfg));
        }

        if (mProcess.application != null) {
            mProcess.application.onConfigurationChanged(new Configuration(newCfg));
        }
    }

    @SuppressWarnings("deprecation")
    private void syncActivityConfigurationFields(ActivityRecord record,
                                                 Configuration newCfg,
                                                 DisplayMetrics newDm) {
        if (record == null || record.activity == null) return;
        setFieldIfPresent(Activity.class, record.activity, "mCurrentConfig", new Configuration(newCfg));
        Resources actRes = record.activity.getResources();
        if (actRes != null && actRes != mProcess.resources) {
            try {
                actRes.updateConfiguration(newCfg, newDm);
            } catch (Throwable ignored) {
                // Best-effort Activity-local Resources sync.
            }
        }
        if (record.activityClientRecord != null) {
            Class<?> acrCls = record.activityClientRecord.getClass();
            setFieldIfPresent(acrCls, record.activityClientRecord, "overrideConfig", new Configuration(newCfg));
        }
    }

    private static int getActivityRealConfigChanges(ActivityInfo info) {
        if (info == null) return 0;
        try {
            Method m = ActivityInfo.class.getMethod("getRealConfigChanged");
            Object res = m.invoke(info);
            if (res instanceof Integer) {
                return (Integer) res;
            }
        } catch (Throwable ignored) {
            // Fallback to raw bitmask below.
        }
        return info.configChanges;
    }

    private static boolean handlesResizeInPlace(ActivityRecord record) {
        if (record == null || record.activityInfo == null) return false;
        int handled = getActivityRealConfigChanges(record.activityInfo);
        int resizeMask = ActivityInfo.CONFIG_SCREEN_SIZE | ActivityInfo.CONFIG_SMALLEST_SCREEN_SIZE;
        return (handled & resizeMask) == resizeMask;
    }

    /**
     * Gracefully pauses, stops, and destroys every Activity in the Task stack during process shutdown.
     */
    public void shutdownAll() {
        List<ActivityRecord> snapshot;
        synchronized (this) {
            snapshot = new ArrayList<>(mTaskStack);
            mTaskStack.clear();
            mRecordsByToken.clear();
        }
        for (int i = snapshot.size() - 1; i >= 0; i--) {
            ActivityRecord r = snapshot.get(i);
            try {
                if (r.activity != null && r.state != ActivityRecord.State.DESTROYED) {
                    // A final pause must expose isFinishing() before callbacks
                    // decide whether the Activity can resume.
                    r.finishing = true;
                    setFieldIfPresent(Activity.class, r.activity, "mFinished", Boolean.TRUE);
                    if (r.state == ActivityRecord.State.RESUMED) {
                        performPause(r.activity);
                        r.state = ActivityRecord.State.PAUSED;
                    }
                    // SurfaceView owners must receive surfaceDestroyed before
                    // onDestroy tears down their render thread and its Looper.
                    if (r.viewRoot != null) r.viewRoot.setActive(false);
                    if (r.state != ActivityRecord.State.STOPPED) {
                        performStop(r.activity);
                        r.state = ActivityRecord.State.STOPPED;
                    }
                    performDestroy(r);
                    r.state = ActivityRecord.State.DESTROYED;
                }
            } catch (Throwable t) {
                ArtletBootstrap.reportUncaughtError("shutdown:" + r.className, t);
            } finally {
                mProcess.serviceBindings.release(r.context);
                if (r.viewRoot != null) {
                    r.viewRoot.detachAndRelease();
                    r.viewRoot = null;
                }
                unregisterFromActivityThread(r);
            }
        }
    }

    // ---- Internal main-Looper transition implementations ----

    private void performStartActivityOnMain(IBinder resultToToken,
                                            String resultWho,
                                            String targetClass,
                                            Intent intent,
                                            int requestCode) {
        ActivityRecord next = null;
        try {
            ActivityRecord prevTop;
            ActivityRecord callerRecord;
            synchronized (this) {
                prevTop = getTopRecord();
                callerRecord = resultToToken != null ? mRecordsByToken.get(resultToToken) : null;
            }

            long lastInputSeq = Math.max(
                    ArtletBootstrap.getCompletedInputSeq(),
                    (prevTop != null && prevTop.viewRoot != null)
                            ? prevTop.viewRoot.getLastCommittedInputSeq()
                            : 0L);

            // 1. Pause the previous top. It may remain visible beneath the new Activity.
            if (prevTop != null && prevTop.state == ActivityRecord.State.RESUMED) {
                performPause(prevTop.activity);
                prevTop.state = ActivityRecord.State.PAUSED;
                if (prevTop.viewRoot != null) {
                    prevTop.viewRoot.pauseInput();
                }
                syncActivityClientRecordState(prevTop);
            }

            // 2. Create, attach, and launch the new Activity on top of the Task stack.
            next = createRecord(targetClass, intent, callerRecord, resultWho, requestCode);
            instantiateAndAttach(next, null);
            synchronized (this) {
                mTaskStack.add(next);
                mRecordsByToken.put(next.token, next);
            }
            registerInActivityThread(next);

            performCreate(next.activity, null);
            next.state = ActivityRecord.State.CREATED;
            startAfterCreate(next);
            performResume(next.activity);
            next.state = ActivityRecord.State.RESUMED;

            attachActivityViewRoot(next, /*active=*/true);
            syncActivityClientRecordState(next);

            reconcileVisibleStack(null);
            notifyNativeActivityChanged();
            if (next.viewRoot != null) {
                HostViewRoot.TraversalOutcome outcome = next.viewRoot.performTraversalsNow(
                        lastInputSeq, true, NativeBridge.FRAME_CAUSE_ACTIVITY_TRANSITION);
                if (outcome == HostViewRoot.TraversalOutcome.FAILED
                        || outcome == HostViewRoot.TraversalOutcome.INACTIVE) {
                    throw new IllegalStateException(
                            "Foreground frame commit failed for " + next.className + " (" + outcome + ")");
                }
            }
        } catch (Throwable t) {
            if (next != null) {
                synchronized (this) {
                    mTaskStack.remove(next);
                    mRecordsByToken.remove(next.token);
                    HostServiceRegistry.releaseActivityResults(next.token);
                }
                next.state = ActivityRecord.State.DESTROYED;
                if (next.viewRoot != null) {
                    next.viewRoot.detachAndRelease();
                    next.viewRoot = null;
                }
                unregisterFromActivityThread(next);
            }
            try {
                reconcileVisibleStack(null);
                notifyNativeActivityChanged();
                ActivityRecord top = getTopRecord();
                if (top != null && top.viewRoot != null) top.viewRoot.scheduleTraversals();
            } catch (Throwable restoreFailure) {
                t.addSuppressed(restoreFailure);
            }
            ArtletBootstrap.reportUncaughtError("startActivity:" + targetClass, t);
        }
    }

    private void performFinishActivityOnMain(ActivityRecord record) {
        try {
            boolean isTop;
            ActivityRecord nextTop = null;
            synchronized (this) {
                int idx = mTaskStack.indexOf(record);
                if (idx < 0) {
                    return;
                }
                isTop = (idx == mTaskStack.size() - 1);
            }

            long lastInputSeq = Math.max(
                    ArtletBootstrap.getCompletedInputSeq(),
                    (record.viewRoot != null) ? record.viewRoot.getLastCommittedInputSeq() : 0L);

            if (isTop) {
                // 1. Pause finishing top Activity and deactivate its HostViewRoot.
                if (record.state == ActivityRecord.State.RESUMED) {
                    performPause(record.activity);
                    record.state = ActivityRecord.State.PAUSED;
                    syncActivityClientRecordState(record);
                }
                if (record.viewRoot != null) {
                    record.viewRoot.setActive(false);
                }

                synchronized (this) {
                    mTaskStack.remove(record);
                    nextTop = getTopRecord();
                }

                // 2-3. Start the cleanup-protected region immediately after removing from mTaskStack
                // so a throwing onRestart/onStart/onResume/onStop can never orphan record's GPU surface,
                // service bindings, token registration, or ActivityThread entry.
                Throwable primaryError = null;
                try {
                    if (nextTop != null && nextTop.activity != null
                            && nextTop.state != ActivityRecord.State.DESTROYED) {
                        try {
                            reconcileVisibleStack(record);
                        } catch (Throwable t) {
                            primaryError = t;
                        }
                    }
                    try {
                        if (record.state != ActivityRecord.State.STOPPED) {
                            performStop(record.activity);
                            record.state = ActivityRecord.State.STOPPED;
                        }
                    } catch (Throwable t) {
                        if (primaryError == null) primaryError = t;
                    }
                    try {
                        performDestroy(record);
                    } catch (Throwable t) {
                        if (primaryError == null) primaryError = t;
                    }
                } finally {
                    record.state = ActivityRecord.State.DESTROYED;
                    mProcess.serviceBindings.release(record.context);
                    if (record.viewRoot != null) {
                        record.viewRoot.detachAndRelease();
                        record.viewRoot = null;
                    }
                    synchronized (this) {
                        mRecordsByToken.remove(record.token);
                        HostServiceRegistry.releaseActivityResults(record.token);
                    }
                    unregisterFromActivityThread(record);
                }

                notifyNativeActivityChanged();
                if (primaryError != null) {
                    throw primaryError;
                }
                if (nextTop != null && nextTop.state == ActivityRecord.State.RESUMED && nextTop.viewRoot != null) {
                    HostViewRoot.TraversalOutcome outcome =
                            nextTop.viewRoot.performTraversalsNow(
                                    lastInputSeq, true, NativeBridge.FRAME_CAUSE_ACTIVITY_TRANSITION);
                    if (outcome == HostViewRoot.TraversalOutcome.FAILED
                            || outcome == HostViewRoot.TraversalOutcome.INACTIVE) {
                        throw new IllegalStateException(
                                "Resumed foreground frame commit failed for " + nextTop.className
                                        + " (" + outcome + ")");
                    }
                }
            } else {
                // Non-top Activity finishing (e.g. splash screen: startActivity(Main); finish()).
                synchronized (this) {
                    mTaskStack.remove(record);
                    mRecordsByToken.remove(record.token);
                    HostServiceRegistry.releaseActivityResults(record.token);
                }
                Throwable primaryError = null;
                try {
                    try {
                        if (record.state == ActivityRecord.State.RESUMED) {
                            performPause(record.activity);
                            record.state = ActivityRecord.State.PAUSED;
                        }
                    } catch (Throwable t) {
                        primaryError = t;
                    }
                    try {
                        if (record.viewRoot != null) record.viewRoot.setActive(false);
                        if (record.state != ActivityRecord.State.STOPPED
                                && record.state != ActivityRecord.State.DESTROYED) {
                            performStop(record.activity);
                            record.state = ActivityRecord.State.STOPPED;
                        }
                    } catch (Throwable t) {
                        if (primaryError == null) primaryError = t;
                    }
                    try {
                        if (record.state != ActivityRecord.State.DESTROYED) {
                            performDestroy(record);
                        }
                    } catch (Throwable t) {
                        if (primaryError == null) primaryError = t;
                    }
                } finally {
                    record.state = ActivityRecord.State.DESTROYED;
                    mProcess.serviceBindings.release(record.context);
                    if (record.viewRoot != null) {
                        record.viewRoot.detachAndRelease();
                        record.viewRoot = null;
                    }
                    unregisterFromActivityThread(record);
                }
                // Removing a visible non-top Activity can reveal a previously occluded root.
                reconcileVisibleStack(null);
                notifyNativeActivityChanged();
                ActivityRecord top = getTopRecord();
                if (top != null && top.viewRoot != null) top.viewRoot.scheduleTraversals();
                if (primaryError != null) {
                    throw primaryError;
                }
            }
        } catch (Throwable t) {
            ArtletBootstrap.reportUncaughtError("finishActivity:" + record.className, t);
        }
    }

    /**
     * Resolve the visible suffix of the task on the main Looper. Only the top may resume.
     * Stopped windows that reappear under it receive onRestart/onStart without a spurious
     * onResume/onPause. App callbacks must not run under the task lock.
     */
    private void reconcileVisibleStack(ActivityRecord finished) throws Exception {
        List<ActivityRecord> stack;
        synchronized (this) {
            stack = new ArrayList<>(mTaskStack);
        }
        if (stack.isEmpty()) return;
        ActivityRecord top = stack.get(stack.size() - 1);
        List<HostViewRoot> underlays = new ArrayList<>();
        boolean visible = true;
        for (int i = stack.size() - 1; i >= 0; i--) {
            ActivityRecord record = stack.get(i);
            if (record.state == ActivityRecord.State.DESTROYED) continue;
            if (!visible) {
                stopHidden(record);
                continue;
            }
            ensureStarted(record, record == top);
            if (record == top) {
                if (finished != null && finished.resultTo == top && finished.requestCode >= 0) {
                    dispatchActivityResult(top.activity, finished.resultWho, finished.requestCode,
                            finished.pendingResultCode, finished.pendingResultData);
                }
                if (top.state != ActivityRecord.State.RESUMED) {
                    performResume(top.activity);
                    top.state = ActivityRecord.State.RESUMED;
                }
                if (top.viewRoot != null) top.viewRoot.setActive(true);
            } else if (record.viewRoot != null) {
                underlays.add(record.viewRoot);
            }
            syncActivityClientRecordState(record);
            visible = record.isTranslucent();
        }
        if (top.viewRoot != null) {
            java.util.Collections.reverse(underlays);
            top.viewRoot.setUnderlays(underlays);
        }
    }

    private void stopHidden(ActivityRecord record) {
        if (record.viewRoot != null) record.viewRoot.setActive(false);
        if (record.state != ActivityRecord.State.PAUSED && record.state != ActivityRecord.State.STARTED) {
            return;
        }
        performStop(record.activity);
        record.state = ActivityRecord.State.STOPPED;
        Bundle saved = new Bundle();
        saved.setClassLoader(mProcess.appClassLoader);
        performSaveInstanceState(record.activity, saved);
        record.savedState = saved;
        syncActivityClientRecordState(record);
    }

    private void ensureStarted(ActivityRecord record, boolean foreground) throws Exception {
        if (record.pendingConfigChange) {
            applyActivityConfiguration(record, foreground);
        }
        if (record.state == ActivityRecord.State.STOPPED) {
            performRestartAndStart(record.activity);
            record.state = ActivityRecord.State.STARTED;
        } else if (record.state == ActivityRecord.State.CREATED) {
            startAfterCreate(record);
        }
    }

    private void relaunchToStarted(ActivityRecord record, boolean foreground) throws Exception {
        Activity oldActivity = record.activity;

        // 1. Pause & mark mChangingConfigurations=true (matching AOSP ActivityThread) so
        // AndroidX ComponentActivity retains its ViewModelStore across recreate() instead of
        // calling ViewModel.onCleared() during ON_DESTROY.
        if (record.state == ActivityRecord.State.RESUMED) {
            performPause(oldActivity);
            record.state = ActivityRecord.State.PAUSED;
            syncActivityClientRecordState(record);
        }
        setFieldIfPresent(Activity.class, oldActivity, "mChangingConfigurations", Boolean.TRUE);
        if (record.viewRoot != null) {
            record.viewRoot.setActive(false);
        }
        if (record.state != ActivityRecord.State.STOPPED) {
            performStop(oldActivity);
            record.state = ActivityRecord.State.STOPPED;
            syncActivityClientRecordState(record);
        }

        Bundle savedState = new Bundle();
        savedState.setClassLoader(mProcess.appClassLoader);
        performSaveInstanceState(oldActivity, savedState);
        record.savedState = savedState;

        Object nonConfig = retainNonConfigurationInstances(oldActivity);

        try {
            performDestroy(record);
        } finally {
            record.state = ActivityRecord.State.DESTROYED;
            if (record.viewRoot != null) {
                record.viewRoot.detachAndRelease();
                record.viewRoot = null;
            }
        }

        // 2. Instantiate & attach fresh Activity with the same token, intent, and retained ViewModels.
        instantiateAndAttach(record, nonConfig);
        updateActivityClientRecord(record);

        // 3. Restore the new instance before attaching its view root.
        performCreate(record.activity, savedState);
        record.state = ActivityRecord.State.CREATED;
        startAfterCreate(record);

        attachActivityViewRoot(record, foreground);
    }

    // ---- Activity instantiation, reflection, and ActivityThread bookkeeping ----

    private ActivityRecord createRecord(String className,
                                        Intent intent,
                                        ActivityRecord resultTo,
                                        String resultWho,
                                        int requestCode) {
        String resolvedClass = ApkManifestParser.resolveClassName(
                mProcess.deviceState.packageName, className);
        int themeResId = mProcess.manifest.effectiveThemeResIdFor(resolvedClass);
        if (themeResId == 0) {
            themeResId = android.R.style.Theme_Material_Light_NoActionBar;
        }

        ActivityInfo info;
        try {
            info = mProcess.packageManager.getActivityInfo(
                    new ComponentName(mProcess.deviceState.packageName, resolvedClass),
                    android.content.pm.PackageManager.GET_META_DATA);
        } catch (android.content.pm.PackageManager.NameNotFoundException e) {
            // --entry may name an explicit class outside the launcher list.
            info = new ActivityInfo();
            info.packageName = mProcess.deviceState.packageName;
            info.name = resolvedClass;
            info.applicationInfo = mProcess.applicationContext.getApplicationInfo();
            if (info.applicationInfo != null
                    && (info.applicationInfo.flags & ApplicationInfo.FLAG_HARDWARE_ACCELERATED) != 0) {
                info.flags |= ActivityInfo.FLAG_HARDWARE_ACCELERATED;
            }
        }
        if (info.theme == 0) {
            info.theme = themeResId;
        }

        IBinder token = createActivityToken(resolvedClass);
        ActivityRecord record = new ActivityRecord(
                token, mIdentSeq.getAndIncrement(), resolvedClass, info, intent);
        record.resultTo = resultTo;
        record.resultWho = resultWho;
        record.requestCode = requestCode;
        return record;
    }

    private void instantiateAndAttach(ActivityRecord record, Object lastNonConfig) throws Exception {
        HostWindowManager wm = new HostWindowManager(mProcess.deviceState);
        int themeResId = record.activityInfo.theme != 0
                ? record.activityInfo.theme
                : android.R.style.Theme_Material_Light_NoActionBar;
        HostContext actCtx = mProcess.componentContext(wm, themeResId);

        Instrumentation liveInstr = mProcess.getLiveInstrumentation();
        Activity activity = liveInstr.newActivity(
                mProcess.appClassLoader, record.className, record.intent);

        Configuration configCopy = new Configuration(mProcess.configuration);
        attachActivityReflectively(
                activity,
                actCtx,
                mProcess.activityThread,
                liveInstr,
                mProcess.application,
                record.token,
                record.ident,
                record.intent,
                record.activityInfo,
                configCopy,
                lastNonConfig);

        // Like ActivityThread, apply the theme to the Activity and its Window before onCreate.
        activity.setTheme(themeResId);

        record.activity = activity;
        record.translucentTheme = isTranslucentOrFloating(activity);
        record.context = actCtx;
        record.windowManager = wm;
        record.currentConfig = new Configuration(configCopy);
        record.pendingConfigChange = false;
    }

    private static boolean shouldUseHardwareAcceleration(ActivityRecord record) {
        boolean gpuSelected;
        try {
            gpuSelected = NativeBridge.nativeIsGpuRendererSelected();
        } catch (Throwable ignored) {
            return false;
        }
        if (!gpuSelected) {
            return false;
        }
        boolean manifestEnabled = record.activityInfo != null
                && (record.activityInfo.flags & ActivityInfo.FLAG_HARDWARE_ACCELERATED) != 0;
        boolean windowEnabled = false;
        if (record.activity != null && record.activity.getWindow() != null
                && record.activity.getWindow().getAttributes() != null) {
            windowEnabled = (record.activity.getWindow().getAttributes().flags
                    & WindowManager.LayoutParams.FLAG_HARDWARE_ACCELERATED) != 0;
        }
        return manifestEnabled || windowEnabled;
    }

    private static boolean isTranslucentOrFloating(Activity activity) {
        TypedArray attrs = activity.obtainStyledAttributes(new int[]{
                android.R.attr.windowIsFloating, android.R.attr.windowIsTranslucent});
        try {
            return attrs.getBoolean(0, false) || attrs.getBoolean(1, false);
        } finally {
            attrs.recycle();
        }
    }

    private void attachActivityViewRoot(ActivityRecord record, boolean active) throws Exception {
        if (record.activity == null) return;
        Window win = record.activity.getWindow();
        View decor = win != null ? win.getDecorView() : null;
        if (decor == null) return;

        // The app may select its theme in onCreate. Resolve the effective Window attributes
        // after decor installation, as in ActivityInfo.isTranslucentOrFloating on Android 17.
        record.translucentTheme = isTranslucentOrFloating(record.activity);
        // Activity.onWindowAttributesChanged forwards layout/alpha/dim changes via this field.
        setFieldIfPresent(Activity.class, record.activity, "mDecor", decor);
        boolean useHwAccel = shouldUseHardwareAcceleration(record);
        HostViewRoot root = new HostViewRoot(
                record.activity,
                decor,
                record.context,
                mProcess.mainHandler,
                mProcess.deviceState.widthPx,
                mProcess.deviceState.heightPx,
                useHwAccel);
        try {
            root.setActive(active);
            root.attach();
            record.viewRoot = root;
        } catch (Throwable t) {
            root.detachAndRelease();
            throw t;
        }
    }

    private String resolveTargetActivityClass(Intent intent) {
        ResolveInfo match = mProcess.packageManager.resolveLocalActivity(intent);
        if (match == null) return null;
        ActivityInfo info = match.activityInfo;
        return info.targetActivity != null ? info.targetActivity : info.name;
    }

    /**
     * Creates a pure IBinder proxy (NOT instanceof android.os.Binder) so Android 17's
     * ActivityThread.scheduleRelaunchActivityIfPossible() allows Activity.recreate() to proceed.
     */
    private static IBinder createActivityToken(final String label) {
        final Object identity = new Object();
        return (IBinder) Proxy.newProxyInstance(
                IBinder.class.getClassLoader(),
                new Class<?>[]{IBinder.class},
                (proxy, method, args) -> {
                    String name = method.getName();
                    if ("equals".equals(name)) return args != null && args.length == 1 && args[0] == proxy;
                    if ("hashCode".equals(name)) return System.identityHashCode(identity);
                    if ("toString".equals(name)) {
                        return "ArtletActivityToken(" + label + "@" + Integer.toHexString(System.identityHashCode(identity)) + ")";
                    }
                    if ("isBinderAlive".equals(name) || "pingBinder".equals(name)) return Boolean.TRUE;
                    return HostServiceRegistry.defaultValueFor(method.getReturnType());
                });
    }

    @SuppressWarnings("unchecked")
    private void registerInActivityThread(ActivityRecord record) {
        try {
            Class<?> atCls = Class.forName("android.app.ActivityThread");
            Class<?> acrCls = Class.forName("android.app.ActivityThread$ActivityClientRecord");
            Constructor<?> ctor = acrCls.getDeclaredConstructor();
            ctor.setAccessible(true);
            Object acr = ctor.newInstance();
            setFieldIfPresent(acrCls, acr, "token", record.token);
            setFieldIfPresent(acrCls, acr, "ident", record.ident);
            setFieldIfPresent(acrCls, acr, "intent", record.intent);
            setFieldIfPresent(acrCls, acr, "activityInfo", record.activityInfo);
            setFieldIfPresent(acrCls, acr, "activity", record.activity);
            setFieldIfPresent(acrCls, acr, "packageInfo", mProcess.applicationContext.getLoadedApk());
            if (record.activity != null) {
                setFieldIfPresent(acrCls, acr, "window", record.activity.getWindow());
            }
            record.activityClientRecord = acr;

            Field mActivitiesField = atCls.getDeclaredField("mActivities");
            mActivitiesField.setAccessible(true);
            Map<IBinder, Object> map = (Map<IBinder, Object>) mActivitiesField.get(mProcess.activityThread);
            if (map != null) {
                map.put(record.token, acr);
            }
        } catch (Throwable t) {
            System.err.println("[Artlet][HostActivityManager] Warning registering ActivityClientRecord: " + t);
        }
    }

    private void updateActivityClientRecord(ActivityRecord record) {
        Object acr = record.activityClientRecord;
        if (acr == null) {
            registerInActivityThread(record);
            return;
        }
        Class<?> acrCls = acr.getClass();
        setFieldIfPresent(acrCls, acr, "activity", record.activity);
        if (record.activity != null) {
            setFieldIfPresent(acrCls, acr, "window", record.activity.getWindow());
        }
    }

    private void syncActivityClientRecordState(ActivityRecord record) {
        Object acr = record.activityClientRecord;
        if (acr == null) return;
        Class<?> acrCls = acr.getClass();
        boolean paused = record.state != ActivityRecord.State.RESUMED;
        boolean stopped = (record.state == ActivityRecord.State.STOPPED
                || record.state == ActivityRecord.State.DESTROYED);
        setFieldIfPresent(acrCls, acr, "paused", paused);
        setFieldIfPresent(acrCls, acr, "stopped", stopped);
    }

    @SuppressWarnings("unchecked")
    private void unregisterFromActivityThread(ActivityRecord record) {
        try {
            Class<?> atCls = Class.forName("android.app.ActivityThread");
            Field mActivitiesField = atCls.getDeclaredField("mActivities");
            mActivitiesField.setAccessible(true);
            Map<IBinder, Object> map = (Map<IBinder, Object>) mActivitiesField.get(mProcess.activityThread);
            if (map != null) {
                map.remove(record.token);
            }
        } catch (Throwable ignored) {
            // Best-effort cleanup.
        }
        record.activityClientRecord = null;
    }

    private void notifyNativeActivityChanged() {
        ActivityRecord top = getTopRecord();
        String topName = top != null ? top.effectiveClassName() : "";
        NativeBridge.nativeOnActivityChanged(topName, getBackstackJson());
        notifyNativeDisplayChanged();
    }

    private void performConfigurationChanged(Activity activity, Configuration newConfig) {
        activity.onConfigurationChanged(newConfig);
    }

    private void dispatchMultiWindowModeChanged(Activity activity, boolean inMultiWindow, Configuration newConfig) {
        invokeActivityLifecycle(activity, "dispatchMultiWindowModeChanged",
                new Class<?>[]{boolean.class, Configuration.class},
                new Object[]{inMultiWindow, newConfig},
                () -> {
                    setFieldIfPresent(Activity.class, activity, "mIsInMultiWindowMode", inMultiWindow);
                    activity.onMultiWindowModeChanged(inMultiWindow, newConfig);
                });
    }

    private void performCreate(Activity activity, Bundle savedState) {
        mProcess.getLiveInstrumentation().callActivityOnCreate(activity, savedState);
    }

    // ActivityThread calls onPostCreate once per instance, after any restore and
    // before the first resume. A stopped instance follows performRestartAndStart.
    private void startAfterCreate(ActivityRecord record) {
        Activity activity = record.activity;
        Bundle savedState = record.savedState;
        invokeActivityLifecycle(activity, "performStart",
                new Class<?>[]{String.class}, new Object[]{"Artlet"},
                () -> mProcess.getLiveInstrumentation().callActivityOnStart(activity));
        record.state = ActivityRecord.State.STARTED;
        performRestoreInstanceState(activity, savedState);
        mProcess.getLiveInstrumentation().callActivityOnPostCreate(activity, savedState);
    }

    private void performRestartAndStart(Activity activity) {
        invokeActivityLifecycle(activity, "performRestart",
                new Class<?>[]{boolean.class}, new Object[]{Boolean.TRUE},
                () -> {
                    Instrumentation instr = mProcess.getLiveInstrumentation();
                    instr.callActivityOnRestart(activity);
                    instr.callActivityOnStart(activity);
                });
    }

    private void performRestoreInstanceState(Activity activity, Bundle savedState) {
        if (savedState == null) return;
        mProcess.getLiveInstrumentation().callActivityOnRestoreInstanceState(activity, savedState);
    }

    private void performResume(Activity activity) {
        invokeActivityLifecycle(activity, "performResume",
                new Class<?>[]{boolean.class, String.class}, new Object[]{Boolean.FALSE, "Artlet"},
                () -> mProcess.getLiveInstrumentation().callActivityOnResume(activity));
    }

    private void performPause(Activity activity) {
        mProcess.getLiveInstrumentation().callActivityOnPause(activity);
    }

    private void performStop(Activity activity) {
        invokeActivityLifecycle(activity, "performStop",
                new Class<?>[]{boolean.class, String.class}, new Object[]{Boolean.FALSE, "Artlet"},
                () -> mProcess.getLiveInstrumentation().callActivityOnStop(activity));
    }

    private void performSaveInstanceState(Activity activity, Bundle outState) {
        mProcess.getLiveInstrumentation().callActivityOnSaveInstanceState(activity, outState);
    }

    private void performDestroy(ActivityRecord record) {
        Activity activity = record.activity;
        try {
            mProcess.getLiveInstrumentation().callActivityOnDestroy(activity);
        } finally {
            mProcess.serviceBindings.release(record.context);
        }
    }

    private static Object retainNonConfigurationInstances(Activity activity) {
        try {
            Method m = Activity.class.getDeclaredMethod("retainNonConfigurationInstances");
            m.setAccessible(true);
            return m.invoke(activity);
        } catch (Throwable t) {
            System.err.println("[Artlet][Lifecycle] Warning retaining NonConfigurationInstances: " + t);
            return null;
        }
    }

    private static void dispatchActivityResult(Activity activity,
                                               String who,
                                               int requestCode,
                                               int resultCode,
                                               Intent data) throws ReflectiveOperationException {
        try {
            Method m = Activity.class.getDeclaredMethod(
                    "dispatchActivityResult", String.class, int.class, int.class, Intent.class, String.class);
            m.setAccessible(true);
            m.invoke(activity, who, requestCode, resultCode, data, "ACTIVITY_RESULT");
        } catch (NoSuchMethodException | IllegalAccessException unavailable) {
            // Only fall back if dispatch never ran. An app exception must not replay the result.
            Method m = Activity.class.getDeclaredMethod(
                    "onActivityResult", int.class, int.class, Intent.class);
            m.setAccessible(true);
            m.invoke(activity, requestCode, resultCode, data);
        }
    }

    private static void invokeActivityLifecycle(Activity activity,
                                                String methodName,
                                                Class<?>[] paramTypes,
                                                Object[] args,
                                                Runnable fallback) {
        Method m;
        try {
            m = Activity.class.getDeclaredMethod(methodName, paramTypes);
            m.setAccessible(true);
        } catch (NoSuchMethodException e) {
            System.err.println("[Artlet][Lifecycle] Fallback for missing Activity." + methodName);
            fallback.run();
            return;
        }
        try {
            m.invoke(activity, args);
        } catch (IllegalAccessException e) {
            System.err.println("[Artlet][Lifecycle] Fallback for inaccessible Activity." + methodName);
            fallback.run();
        } catch (InvocationTargetException e) {
            // Never retry via fallback on app-thrown exceptions; propagate the original cause.
            Throwable cause = e.getTargetException();
            if (cause instanceof RuntimeException) {
                throw (RuntimeException) cause;
            }
            if (cause instanceof Error) {
                throw (Error) cause;
            }
            throw new RuntimeException("Uncaught exception in Activity." + methodName, cause);
        }
    }

    private static void attachActivityReflectively(Activity activity,
                                                   Context context,
                                                   Object activityThread,
                                                   Instrumentation instr,
                                                   Application app,
                                                   IBinder token,
                                                   int ident,
                                                   Intent intent,
                                                   ActivityInfo info,
                                                   Configuration config,
                                                   Object lastNonConfig) throws Exception {
        Class<?> atCls = Class.forName("android.app.ActivityThread");
        Class<?> nonConfigCls = Class.forName("android.app.Activity$NonConfigurationInstances");
        Method target = null;
        for (Method m : Activity.class.getDeclaredMethods()) {
            if ("attach".equals(m.getName())) {
                if (target == null || m.getParameterCount() > target.getParameterCount()) {
                    target = m;
                }
            }
        }
        if (target == null) {
            throw new NoSuchMethodException("Activity.attach() not found");
        }
        target.setAccessible(true);

        Class<?>[] pTypes = target.getParameterTypes();
        Object[] args = new Object[pTypes.length];
        int binderIndex = 0;

        for (int i = 0; i < pTypes.length; i++) {
            Class<?> pt = pTypes[i];
            if (pt == Context.class) {
                args[i] = context;
            } else if (pt == atCls) {
                args[i] = activityThread;
            } else if (pt == Instrumentation.class) {
                args[i] = instr;
            } else if (pt == Application.class) {
                args[i] = app;
            } else if (pt == Intent.class) {
                args[i] = intent;
            } else if (pt == ActivityInfo.class) {
                args[i] = info;
            } else if (pt == Configuration.class) {
                args[i] = config;
            } else if (pt == nonConfigCls) {
                args[i] = lastNonConfig;
            } else if (pt == CharSequence.class) {
                args[i] = info.name;
            } else if (pt == IBinder.class) {
                args[i] = (binderIndex == 0) ? token : null;
                binderIndex++;
            } else if (pt == int.class) {
                args[i] = ident;
            } else if (pt == boolean.class) {
                args[i] = Boolean.FALSE;
            } else {
                args[i] = null;
            }
        }
        target.invoke(activity, args);
    }

    private static void setFieldIfPresent(Class<?> cls, Object obj, String name, Object val) {
        try {
            Field f = cls.getDeclaredField(name);
            f.setAccessible(true);
            f.set(obj, val);
        } catch (Throwable ignored) {
            // Optional across Android versions.
        }
    }

    private static void appendJsonEscaped(StringBuilder sb, String s) {
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if (c == '"' || c == '\\') {
                sb.append('\\').append(c);
            } else {
                sb.append(c);
            }
        }
    }
}
