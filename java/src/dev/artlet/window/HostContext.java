package dev.artlet.window;

import android.app.ActivityManager;
import android.app.AppComponentFactory;
import android.content.AttributionSource;
import android.content.BroadcastReceiver;
import android.content.ComponentName;
import android.content.ContentResolver;
import android.content.Context;
import android.content.ContextWrapper;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.IntentSender;
import android.content.pm.ActivityInfo;
import android.content.pm.ResolveInfo;
import android.content.ServiceConnection;
import android.content.SharedPreferences;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageManager;
import android.content.res.AssetManager;
import android.content.res.Configuration;
import android.content.res.Resources;
import android.database.DatabaseErrorHandler;
import android.database.sqlite.SQLiteDatabase;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.view.Display;
import android.view.LayoutInflater;
import android.view.WindowManager;

import dev.artlet.app.HostServiceBindings;
import dev.artlet.services.DeviceState;
import dev.artlet.services.HostContentResolver;
import dev.artlet.services.HostJobScheduler;
import dev.artlet.services.HostPackageManager;
import dev.artlet.services.HostServiceRegistry;
import dev.artlet.services.HostCompatServices;
import dev.artlet.services.HostDeviceServices;
import dev.artlet.services.HostSharedPreferences;
import dev.artlet.services.HostStorageServices;
import dev.artlet.services.HostSystemManagers;
import dev.artlet.services.TelemetryLog;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileNotFoundException;
import java.io.FileOutputStream;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.Executor;

/**
 * Artlet host Context implementation built over a real ContextImpl base (required by
 * Android 17 final ContextWrapper forwarding methods such as canLoadUnsafeResources()).
 */
public final class HostContext extends ContextWrapper {
    private static final ConcurrentHashMap<String, HostSharedPreferences> SHARED_PREFS_CACHE =
            new ConcurrentHashMap<>();

    private static final class RegisteredReceiver {
        final BroadcastReceiver receiver;
        final String className;

        RegisteredReceiver(String className) {
            this.className = className;
            receiver = null;
            filter = null;
            scheduler = null;
        }
        final IntentFilter filter;
        final Handler scheduler;

        RegisteredReceiver(BroadcastReceiver receiver, IntentFilter filter, Handler scheduler) {
            this.className = null;
            this.receiver = receiver;
            this.filter = new IntentFilter(filter);
            this.scheduler = scheduler;
        }
    }

    private static final List<RegisteredReceiver> LOCAL_RECEIVERS = new CopyOnWriteArrayList<>();

    private final DeviceState mState;
    private final File mStorageRoot;
    private final boolean mDeviceProtectedStorage;
    private final String mPackageNameOverride;
    private final Resources mResources;
    private final AssetManager mAssets;
    private final Resources.Theme mTheme;
    private final ApplicationInfo mAppInfo;
    private final HostPackageManager mPackageManager;
    private final java.util.Map<String, Object> mDeviceServices = new java.util.HashMap<>();
    private final HostContentResolver mContentResolver;
    private volatile ClassLoader mClassLoader;
    private volatile AppComponentFactory mAppComponentFactory = new AppComponentFactory();
    private volatile Object mLoadedApk;
    private final Looper mMainLooper;
    private final Executor mMainExecutor;
    private final HostWindowManager mWindowManager;
    private final WindowManager mWindowService;
    private android.os.IBinder mWindowContextToken;
    private final Display mDisplay;
    private LayoutInflater mLayoutInflater;
    private android.hardware.display.DisplayManager mDisplayManager;
    private Object mActivityManager;
    private android.net.ConnectivityManager mConnectivityManager;
    private android.app.LocaleManager mLocaleManager;
    private android.os.UserManager mUserManager;
    private android.app.AppOpsManager mAppOpsManager;
    private HostJobScheduler mJobScheduler;
    private android.app.NotificationManager mNotificationManager;
    private android.os.Vibrator mVibrator;
    private android.os.VibratorManager mVibratorManager;
    private android.os.PowerManager mPowerManager;
    private android.media.AudioManager mAudioManager;
    private android.app.AlarmManager mAlarmManager;
    private android.app.UiModeManager mUiModeManager;
    private android.app.WallpaperManager mWallpaperManager;
    private Object mDeviceIdleManager;
    private Object mPowerExemptionManager;
    private android.appwidget.AppWidgetManager mAppWidgetManager;
    private android.accounts.AccountManager mAccountManager;
    private android.hardware.SensorManager mSensorManager;
    private android.hardware.camera2.CameraManager mCameraManager;
    private android.os.storage.StorageManager mStorageManager;
    private android.app.usage.StorageStatsManager mStorageStatsManager;
    private android.app.DownloadManager mDownloadManager;
    private android.net.wifi.WifiManager mWifiManager;
    private android.location.LocationManager mLocationManager;
    private android.bluetooth.BluetoothManager mBluetoothManager;
    private android.telephony.TelephonyManager mTelephonyManager;
    private android.telephony.SubscriptionManager mSubscriptionManager;
    private Object mTelephonyRegistryManager;
    private Object mProfilingManager;
    private Object mAccessibilityManager;
    private Object mClipboardManager;
    private Object mInputMethodManager;
    private Object mAutofillManager;
    private Context mAppContext;
    private HostServiceBindings mServiceBindings;
    private int mThemeResId;

    private static Display createHostDisplay(DeviceState state, Resources resources) {
        try {
            Class<?> infoCls = Class.forName("android.view.DisplayInfo");
            Object info = HostServiceRegistry.createHostDisplayInfo(state);
            Class<?> dmgCls = Class.forName("android.hardware.display.DisplayManagerGlobal");
            Object dmg = dmgCls.getMethod("getInstance").invoke(null);
            java.lang.reflect.Constructor<Display> ctor = Display.class.getDeclaredConstructor(
                    dmgCls, int.class, infoCls, Resources.class);
            ctor.setAccessible(true);
            return ctor.newInstance(dmg, Display.DEFAULT_DISPLAY, info, resources);
        } catch (Exception e) {
            throw new RuntimeException("Failed to create host Display", e);
        }
    }

    private static Context allocateBaseContextImpl(DeviceState state, String packageNameOverride) {
        try {
            Class<?> unsafeClass = Class.forName("sun.misc.Unsafe");
            Field theUnsafe = unsafeClass.getDeclaredField("theUnsafe");
            theUnsafe.setAccessible(true);
            Object unsafe = theUnsafe.get(null);

            Class<?> ciClass = Class.forName("android.app.ContextImpl");
            Method alloc = unsafeClass.getMethod("allocateInstance", Class.class);
            Object ci = alloc.invoke(unsafe, ciClass);

            // ContextImpl.getApplicationContext() falls back to mMainThread
            // when there is no LoadedApk, including for component callbacks.
            Field mainThread = ciClass.getDeclaredField("mMainThread");
            mainThread.setAccessible(true);
            mainThread.set(ci, mainThread.getType().getMethod("currentActivityThread").invoke(null));

            String pkg = (packageNameOverride != null && !packageNameOverride.isEmpty())
                    ? packageNameOverride : state.packageName;
            int uid = "android".equals(pkg) ? 1000 : state.logicalUid;

            Field opPkg = ciClass.getDeclaredField("mOpPackageName");
            opPkg.setAccessible(true);
            opPkg.set(ci, pkg);

            Field basePkg = ciClass.getDeclaredField("mBasePackageName");
            basePkg.setAccessible(true);
            basePkg.set(ci, pkg);

            Field attrSrc = ciClass.getDeclaredField("mAttributionSource");
            attrSrc.setAccessible(true);
            attrSrc.set(ci, new AttributionSource.Builder(uid)
                    .setPackageName(pkg)
                    .build());

            Field flags = ciClass.getDeclaredField("mFlags");
            flags.setAccessible(true);
            flags.setInt(ci, Context.CONTEXT_IGNORE_SECURITY);

            Field userField = ciClass.getDeclaredField("mUser");
            userField.setAccessible(true);
            userField.set(ci, android.os.Process.myUserHandle());

            try {
                Field syncField = ciClass.getDeclaredField("mSync");
                syncField.setAccessible(true);
                syncField.set(ci, new Object());
            } catch (NoSuchFieldException ignored) {
                // Optional across Android API levels.
            }

            return (Context) ci;
        } catch (Exception e) {
            throw new RuntimeException("Failed to allocate Android ContextImpl base", e);
        }
    }

    public HostContext(DeviceState state,
                       Resources resources,
                       ClassLoader classLoader,
                       Looper mainLooper,
                       HostWindowManager windowManager,
                       int themeResId) {
        this(state, resources, classLoader, mainLooper, windowManager, null, themeResId);
    }

    public HostContext(DeviceState state,
                       Resources resources,
                       ClassLoader classLoader,
                       Looper mainLooper,
                       HostWindowManager windowManager,
                       HostPackageManager sharedPackageManager,
                       int themeResId) {
        super(allocateBaseContextImpl(state, null));
        mState = state;
        mStorageRoot = state.guestDataDir;
        mDeviceProtectedStorage = false;
        mPackageNameOverride = null;
        mResources = resources;
        mAssets = resources.getAssets();
        mClassLoader = classLoader != null ? classLoader : HostContext.class.getClassLoader();
        mMainLooper = mainLooper;
        mMainExecutor = new Handler(mainLooper)::post;
        mWindowManager = windowManager != null ? windowManager : new HostWindowManager(state);
        mDisplay = state.applicationOnly ? null : createHostDisplay(state, resources);
        mWindowManager.setDefaultDisplay(mDisplay);
        mWindowService = windowManager != null ? windowManager : applicationWindowManager();
        mAppContext = this;

        mPackageManager = sharedPackageManager != null
                ? sharedPackageManager
                : new HostPackageManager(state, resources, this);
        try {
            mAppInfo = mPackageManager.getApplicationInfo(state.packageName, PackageManager.GET_META_DATA);
        } catch (PackageManager.NameNotFoundException e) {
            throw new IllegalStateException("Missing primary package", e);
        }
        mContentResolver = new HostContentResolver(this);

        mTheme = resources.newTheme();
        mThemeResId = themeResId != 0 ? themeResId : android.R.style.Theme_Material_Light_NoActionBar;
        // A splash activity may specify only window attributes. Inherit the
        // application defaults before applying its local overrides.
        if (mAppInfo.theme != 0 && mAppInfo.theme != mThemeResId) {
            mTheme.applyStyle(mAppInfo.theme, true);
        }
        mTheme.applyStyle(mThemeResId, true);
    }

    // Application has no HostViewRoot. Give it the platform manager, which
    // owns the real WindowManagerGlobal reference used by framework and JNI
    // clients. Activity and dialog overlays still go to their host root.
    private WindowManager applicationWindowManager() {
        try {
            return Class.forName("android.view.WindowManagerImpl").asSubclass(WindowManager.class)
                    .getConstructor(Context.class).newInstance(this);
        } catch (ReflectiveOperationException | LinkageError e) {
            System.err.println("[Artlet][HostContext] WindowManagerImpl unavailable: " + e);
            return mWindowManager;
        }
    }

    private HostContext(HostContext source,
                        File storageRoot,
                        boolean deviceProtectedStorage,
                        String packageNameOverride,
                        Resources resourcesOverride,
                        ApplicationInfo appInfoOverride,
                        boolean isolateAppContext) {
        super(allocateBaseContextImpl(source.mState, packageNameOverride));
        mState = source.mState;
        mStorageRoot = storageRoot;
        mDeviceProtectedStorage = deviceProtectedStorage;
        mPackageNameOverride = packageNameOverride;
        mResources = resourcesOverride != null ? resourcesOverride : source.mResources;
        mAssets = mResources.getAssets();
        mClassLoader = source.mClassLoader;
        mAppComponentFactory = source.mAppComponentFactory;
        mMainLooper = source.mMainLooper;
        mMainExecutor = source.mMainExecutor;
        mWindowManager = source.mWindowManager;
        mWindowService = source.mWindowService;
        mDisplay = source.mDisplay;
        mAppContext = isolateAppContext ? this : source.mAppContext;
        mPackageManager = source.mPackageManager;
        mAppInfo = appInfoOverride != null ? appInfoOverride : source.mAppInfo;
        mContentResolver = source.mContentResolver;
        mServiceBindings = source.mServiceBindings;
        mThemeResId = source.mThemeResId;
        mTheme = mResources.newTheme();
        if (mResources.getAssets() == source.mAssets) {
            mTheme.setTo(source.mTheme);
        } else {
            mTheme.applyStyle(mThemeResId, true);
        }
        if (!isolateAppContext
                && (packageNameOverride == null || packageNameOverride.equals(source.mState.packageName))
                && source.mLoadedApk != null) {
            setLoadedApk(source.mLoadedApk);
        }
    }

    private File storageSubDir(String name) {
        File d = new File(mStorageRoot, name);
        d.mkdirs();
        return d;
    }

    public void setServiceBindings(HostServiceBindings bindings) {
        mServiceBindings = bindings;
    }

    public void setClassLoader(ClassLoader classLoader) {
        if (classLoader != null) {
            mClassLoader = classLoader;
        }
    }

    public void setAppComponentFactory(AppComponentFactory factory) {
        if (factory != null) {
            mAppComponentFactory = factory;
        }
    }

    public AppComponentFactory getAppComponentFactory() {
        return mAppComponentFactory;
    }

    public void setLoadedApk(Object loadedApk) {
        if (loadedApk == null) return;
        mLoadedApk = loadedApk;
        try {
            Context base = getBaseContext();
            if (base != null) {
                Field pkgInfoField = base.getClass().getDeclaredField("mPackageInfo");
                pkgInfoField.setAccessible(true);
                pkgInfoField.set(base, loadedApk);
            }
        } catch (Throwable ignored) {
            // Optional across Android API levels.
        }
    }

    public Object getLoadedApk() {
        return mLoadedApk;
    }

    /**
     * Synchronizes this Context's cached Display instance with updated DeviceState dimensions/DPI
     * immediately after a freeform configuration change.
     */
    public void refreshDisplayInfoBestEffort() {
        if (mDisplay == null) return;
        try {
            Object updatedInfo = HostServiceRegistry.createHostDisplayInfo(mState);
            Field diField = Display.class.getDeclaredField("mDisplayInfo");
            diField.setAccessible(true);
            diField.set(mDisplay, updatedInfo);
            try {
                Field validField = Display.class.getDeclaredField("mIsValid");
                validField.setAccessible(true);
                validField.setBoolean(mDisplay, true);
            } catch (Throwable ignored) {
                // Optional field across Android versions.
            }
            try {
                Field cachedField = Display.class.getDeclaredField("mLastCachedTime");
                cachedField.setAccessible(true);
                cachedField.setLong(mDisplay, 0L);
            } catch (Throwable ignored) {
                // Optional field across Android versions.
            }
        } catch (Throwable ignored) {
            // Best-effort live DisplayInfo update.
        }
    }

    @Override
    public ComponentName startService(Intent intent) {
        return mServiceBindings == null ? null : mServiceBindings.start(intent);
    }

    @Override
    public ComponentName startForegroundService(Intent intent) {
        // Same process lifecycle. Host mode has no system notification manager
        // or background process priority to promote.
        return startService(intent);
    }

    @Override
    public boolean stopService(Intent intent) {
        return mServiceBindings != null && mServiceBindings.stop(intent);
    }

    @Override
    public boolean bindService(Intent intent, ServiceConnection connection, int flags) {
        return bindService(intent, flags, mMainExecutor, connection);
    }

    @Override
    public boolean bindService(Intent intent, int flags, Executor executor, ServiceConnection connection) {
        return mServiceBindings != null && mServiceBindings.bind(this, intent, connection,
                Integer.toUnsignedLong(flags), executor);
    }

    @Override
    public boolean bindService(Intent intent, ServiceConnection connection, BindServiceFlags flags) {
        return bindService(intent, flags, mMainExecutor, connection);
    }

    @Override
    public boolean bindService(Intent intent, BindServiceFlags flags, Executor executor,
                               ServiceConnection connection) {
        try {
            // BindServiceFlags.getValue() is a TestApi on the API 37 runtime.
            long value = (Long) BindServiceFlags.class.getMethod("getValue").invoke(flags);
            return mServiceBindings != null && mServiceBindings.bind(this, intent, connection, value, executor);
        } catch (ReflectiveOperationException e) {
            throw new IllegalStateException("Cannot read bind flags", e);
        }
    }

    @Override
    public boolean bindServiceAsUser(Intent intent, ServiceConnection connection, int flags,
                                     android.os.UserHandle user) {
        return android.os.Process.myUserHandle().equals(user) && bindService(intent, connection, flags);
    }

    @Override
    public boolean bindServiceAsUser(Intent intent, ServiceConnection connection, BindServiceFlags flags,
                                     android.os.UserHandle user) {
        return android.os.Process.myUserHandle().equals(user) && bindService(intent, connection, flags);
    }

    @Override
    public void unbindService(ServiceConnection connection) {
        mServiceBindings.unbind(this, connection);
    }

    public void setApplicationContext(Context appContext) {
        if (appContext != null) {
            mAppContext = appContext;
        }
    }

    public DeviceState getDeviceState() {
        return mState;
    }

    public HostWindowManager getHostWindowManager() {
        return mWindowManager;
    }

    public HostPackageManager getHostPackageManager() {
        return mPackageManager;
    }

    @Override
    public AssetManager getAssets() {
        return mAssets;
    }

    @Override
    public Resources getResources() {
        return mResources;
    }

    @Override
    public PackageManager getPackageManager() {
        return mPackageManager;
    }

    @Override
    public ContentResolver getContentResolver() {
        return mContentResolver;
    }

    @Override
    public SharedPreferences getSharedPreferences(String name, int mode) {
        String safeName = (name == null || name.isEmpty()) ? "default" : name.replace('/', '_');
        File prefsDir = new File(mStorageRoot, "shared_prefs");
        File file = new File(prefsDir, safeName + ".xml");
        return SHARED_PREFS_CACHE.computeIfAbsent(file.getAbsolutePath(), k -> new HostSharedPreferences(file));
    }

    @Override
    public boolean deleteSharedPreferences(String name) {
        String safeName = (name == null || name.isEmpty()) ? "default" : name.replace('/', '_');
        File file = new File(new File(mStorageRoot, "shared_prefs"), safeName + ".xml");
        // Serialize deletion with opening the next instance for the same path.
        boolean[] deleted = {false};
        SHARED_PREFS_CACHE.compute(file.getAbsolutePath(), (key, prefs) -> {
            deleted[0] = prefs != null ? prefs.delete() : !file.exists() || file.delete();
            return null;
        });
        return deleted[0];
    }

    @Override
    public FileInputStream openFileInput(String name) throws FileNotFoundException {
        return new FileInputStream(getFileStreamPath(name));
    }

    @Override
    public FileOutputStream openFileOutput(String name, int mode) throws FileNotFoundException {
        File f = getFileStreamPath(name);
        boolean append = (mode & MODE_APPEND) != 0;
        return new FileOutputStream(f, append);
    }

    @Override
    public boolean deleteFile(String name) {
        return getFileStreamPath(name).delete();
    }

    @Override
    public File getFileStreamPath(String name) {
        return new File(getFilesDir(), name);
    }

    @Override
    public String[] fileList() {
        String[] list = getFilesDir().list();
        return list != null ? list : new String[0];
    }

    @Override
    public File getDatabasePath(String name) {
        if (name == null || name.isEmpty()) {
            throw new IllegalArgumentException("Database name must not be empty");
        }
        File f;
        if (name.charAt(0) == File.separatorChar) {
            f = new File(name);
            File parent = f.getParentFile();
            if (parent != null && !parent.exists()) {
                parent.mkdirs();
            }
        } else {
            f = new File(storageSubDir("databases"), name);
        }
        return f;
    }

    @Override
    public SQLiteDatabase openOrCreateDatabase(String name, int mode, SQLiteDatabase.CursorFactory factory) {
        return openOrCreateDatabase(name, mode, factory, null);
    }

    @Override
    public SQLiteDatabase openOrCreateDatabase(String name,
                                               int mode,
                                               SQLiteDatabase.CursorFactory factory,
                                               DatabaseErrorHandler errorHandler) {
        File f = getDatabasePath(name);
        int flags = SQLiteDatabase.CREATE_IF_NECESSARY;
        if ((mode & MODE_ENABLE_WRITE_AHEAD_LOGGING) != 0) {
            flags |= SQLiteDatabase.ENABLE_WRITE_AHEAD_LOGGING;
        }
        if ((mode & MODE_NO_LOCALIZED_COLLATORS) != 0) {
            flags |= SQLiteDatabase.NO_LOCALIZED_COLLATORS;
        }
        return SQLiteDatabase.openDatabase(f.getPath(), factory, flags, errorHandler);
    }

    @Override
    public boolean deleteDatabase(String name) {
        try {
            return SQLiteDatabase.deleteDatabase(getDatabasePath(name));
        } catch (Exception e) {
            return false;
        }
    }

    @Override
    public String[] databaseList() {
        String[] list = storageSubDir("databases").list();
        return list != null ? list : new String[0];
    }

    @Override
    public Intent registerReceiver(BroadcastReceiver receiver, IntentFilter filter) {
        return registerReceiver(receiver, filter, null, null, 0);
    }

    @Override
    public Intent registerReceiver(BroadcastReceiver receiver, IntentFilter filter, int flags) {
        return registerReceiver(receiver, filter, null, null, flags);
    }

    @Override
    public Intent registerReceiver(BroadcastReceiver receiver,
                                   IntentFilter filter,
                                   String broadcastPermission,
                                   Handler scheduler) {
        return registerReceiver(receiver, filter, broadcastPermission, scheduler, 0);
    }

    @Override
    public Intent registerReceiver(BroadcastReceiver receiver,
                                   IntentFilter filter,
                                   String broadcastPermission,
                                   Handler scheduler,
                                   int flags) {
        if (filter == null) return null;
        Intent sticky = filter.hasAction(Intent.ACTION_BATTERY_CHANGED) ? HostDeviceServices.batteryIntent() : null;
        if (sticky != null && filter.match(mContentResolver, sticky, true, "Artlet") < 0) sticky = null;
        if (receiver != null) {
            RegisteredReceiver entry = new RegisteredReceiver(receiver, filter, scheduler);
            LOCAL_RECEIVERS.add(entry);
            if (sticky != null) {
                Intent copy = new Intent(sticky);
                Handler handler = scheduler != null ? scheduler : new Handler(mMainLooper);
                handler.post(() -> {
                    if (LOCAL_RECEIVERS.contains(entry)) receiver.onReceive(this, copy);
                });
            }
        }
        return sticky;
    }

    @Override
    public void unregisterReceiver(BroadcastReceiver receiver) {
        if (receiver == null) return;
        for (RegisteredReceiver rr : LOCAL_RECEIVERS) {
            if (rr.receiver == receiver) {
                LOCAL_RECEIVERS.remove(rr);
            }
        }
    }

    @Override
    public void sendBroadcast(Intent intent) {
        sendBroadcast(intent, null);
    }

    @Override
    public void sendBroadcast(Intent intent, String receiverPermission) {
        if (intent == null) return;
        dispatchBroadcast(intent, null);
    }

    /** Same-process dynamic and manifest receivers. Never load a package from the query catalog. */
    public void dispatchBroadcast(Intent intent, Runnable finished) {
        String pkg = mState.packageName;
        ComponentName target = intent.getComponent();
        Handler main = new Handler(mMainLooper);
        List<RegisteredReceiver> matches = new ArrayList<>();
        if ((intent.getPackage() == null || pkg.equals(intent.getPackage()))
                && (target == null || pkg.equals(target.getPackageName()))) {
            if (target == null) {
                for (RegisteredReceiver rr : LOCAL_RECEIVERS) {
                    if (rr.filter.match(mContentResolver, intent, true, "Artlet") >= 0) matches.add(rr);
                }
            }
            if ((intent.getFlags() & Intent.FLAG_RECEIVER_REGISTERED_ONLY) == 0) {
                Intent local = target == null && intent.getSelector() == null
                        ? new Intent(intent).setPackage(pkg) : intent;
                for (ResolveInfo match : mPackageManager.queryBroadcastReceivers(local, 0)) {
                    ActivityInfo info = match.activityInfo;
                    if (!pkg.equals(info.packageName) || !mState.getProcessName().equals(info.processName)) continue;
                    matches.add(new RegisteredReceiver(info.name));
                }
            }
        }
        if (matches.isEmpty()) {
            if (finished != null) main.post(finished);
            return;
        }
        AtomicInteger remaining = new AtomicInteger(matches.size());
        Runnable done = () -> {
            if (remaining.decrementAndGet() == 0 && finished != null) main.post(finished);
        };
        for (RegisteredReceiver match : matches) {
            Handler handler = match.scheduler != null ? match.scheduler : main;
            Intent copy = new Intent(intent);
            if (!handler.post(() -> {
                try {
                    BroadcastReceiver receiver = match.receiver;
                    if (receiver == null) {
                        copy.setClassName(pkg, match.className);
                        receiver = mAppComponentFactory.instantiateReceiver(mClassLoader, match.className, copy);
                    }
                    receiver.onReceive(this, copy);
                } catch (Throwable t) {
                    dev.artlet.bootstrap.ArtletBootstrap.reportUncaughtError("onReceive", t);
                } finally {
                    done.run();
                }
            })) done.run();
        }
    }

    @Override
    public int checkPermission(String permission, int pid, int uid) {
        TelemetryLog.record(TelemetryLog.Tier.PARTIAL, "Context", "checkPermission");
        return HostPackageManager.applicationPermission(permission);
    }

    @Override
    public int checkCallingPermission(String permission) {
        TelemetryLog.record(TelemetryLog.Tier.PARTIAL, "Context", "checkCallingPermission");
        return HostPackageManager.applicationPermission(permission);
    }

    @Override
    public int checkCallingOrSelfPermission(String permission) {
        TelemetryLog.record(TelemetryLog.Tier.PARTIAL, "Context", "checkCallingOrSelfPermission");
        return HostPackageManager.applicationPermission(permission);
    }

    @Override
    public int checkSelfPermission(String permission) {
        TelemetryLog.record(TelemetryLog.Tier.PARTIAL, "Context", "checkSelfPermission");
        return HostPackageManager.applicationPermission(permission);
    }

    @Override
    public Resources.Theme getTheme() {
        return mTheme;
    }

    @Override
    public void setTheme(int resid) {
        if (resid != 0) {
            mThemeResId = resid;
            mTheme.applyStyle(resid, true);
        }
    }

    public int getThemeResId() {
        return mThemeResId;
    }

    @Override
    public Context getApplicationContext() {
        return mAppContext;
    }

    @Override
    public ApplicationInfo getApplicationInfo() {
        return mAppInfo;
    }

    @Override
    public String getPackageName() {
        return mPackageNameOverride != null ? mPackageNameOverride : mState.packageName;
    }

    @Override
    public String getOpPackageName() {
        return mState.packageName;
    }

    public String getBasePackageName() {
        return mPackageNameOverride != null ? mPackageNameOverride : mState.packageName;
    }

    @Override
    public String getPackageResourcePath() {
        return mState.guestApkPath;
    }

    @Override
    public String getPackageCodePath() {
        return mState.guestApkPath;
    }

    @Override
    public ClassLoader getClassLoader() {
        return mClassLoader;
    }

    @Override
    public void startIntentSender(IntentSender sender, Intent fillIn, int mask, int values, int extra)
            throws IntentSender.SendIntentException {
        startIntentSender(sender, fillIn, mask, values, extra, null);
    }

    @Override
    public void startIntentSender(IntentSender sender, Intent fillIn, int mask, int values, int extra,
                                  Bundle options) throws IntentSender.SendIntentException {
        HostServiceRegistry.startIntentSender(sender, fillIn, mask, values);
    }

    @Override
    public void startActivity(Intent intent) {
        startActivity(intent, null);
    }

    @Override
    public void startActivity(Intent intent, Bundle options) {
        HostServiceRegistry.ActivityManagerBridge am = HostServiceRegistry.getActivityManagerBridge();
        if (am != null && intent != null) {
            am.startActivityFromContext(intent);
        }
    }

    @Override
    public Executor getMainExecutor() {
        return mMainExecutor;
    }

    @Override
    public Looper getMainLooper() {
        return mMainLooper;
    }

    @Override
    public Object getSystemService(String name) {
        Object service = findSystemService(name);
        TelemetryLog.lookup("HostContext.getSystemService", name, service);
        return service;
    }

    private Object findSystemService(String name) {
        if (Context.KEYGUARD_SERVICE.equals(name) || Context.INPUT_SERVICE.equals(name)
                || Context.SHORTCUT_SERVICE.equals(name) || Context.MEDIA_ROUTER_SERVICE.equals(name)
                || Context.MEDIA_SESSION_SERVICE.equals(name) || Context.NSD_SERVICE.equals(name)
                || Context.BATTERY_SERVICE.equals(name) || Context.USB_SERVICE.equals(name)
                || Context.NFC_SERVICE.equals(name)
                || Context.RESTRICTIONS_SERVICE.equals(name) || HostDeviceServices.VOICE.equals(name)) {
            synchronized (mDeviceServices) {
                Object service = mDeviceServices.get(name);
                if (service == null) {
                    service = HostDeviceServices.create(this, name);
                    mDeviceServices.put(name, service);
                }
                return service;
            }
        }
        if (HostCompatServices.supports(name)) {
            synchronized (mDeviceServices) {
                Object service = mDeviceServices.get(name);
                if (service == null) {
                    service = HostCompatServices.create(this, name);
                    if (service != null) {
                        mDeviceServices.put(name, service);
                    }
                }
                return service;
            }
        }
        if (Context.LAYOUT_INFLATER_SERVICE.equals(name)) {
            if (mLayoutInflater == null) {
                mLayoutInflater = new HostLayoutInflater(this);
            }
            return mLayoutInflater;
        }
        if (Context.WINDOW_SERVICE.equals(name)) {
            return mWindowContextToken != null ? mWindowManager : mWindowService;
        }
        if (Context.ACTIVITY_SERVICE.equals(name)) {
            if (mActivityManager == null) {
                try {
                    java.lang.reflect.Constructor<?> ctor = ActivityManager.class
                            .getDeclaredConstructor(Context.class, Handler.class);
                    ctor.setAccessible(true);
                    mActivityManager = ctor.newInstance(this, new Handler(mMainLooper));
                } catch (Throwable t) {
                    System.err.println("[Artlet][HostContext] ActivityManager init failed: " + t);
                }
            }
            return mActivityManager;
        }
        if (Context.CONNECTIVITY_SERVICE.equals(name)) {
            if (mConnectivityManager == null) {
                mConnectivityManager = HostServiceRegistry.createManager(this, name,
                        android.net.ConnectivityManager.class, "android.net.IConnectivityManager");
            }
            return mConnectivityManager;
        }
        if (Context.LOCALE_SERVICE.equals(name)) {
            if (mLocaleManager == null) {
                mLocaleManager = HostServiceRegistry.createManager(this, name,
                        android.app.LocaleManager.class, "android.app.ILocaleManager");
            }
            return mLocaleManager;
        }
        if (Context.APP_OPS_SERVICE.equals(name)) {
            if (mAppOpsManager == null) {
                mAppOpsManager = HostServiceRegistry.createManager(this, name,
                        android.app.AppOpsManager.class, "com.android.internal.app.IAppOpsService");
            }
            return mAppOpsManager;
        }
        if (Context.USER_SERVICE.equals(name)) {
            if (mUserManager == null) {
                mUserManager = HostServiceRegistry.createManager(this, name,
                        android.os.UserManager.class, "android.os.IUserManager");
            }
            return mUserManager;
        }
        if (Context.JOB_SCHEDULER_SERVICE.equals(name)) {
            if (mJobScheduler == null) {
                mJobScheduler = new HostJobScheduler();
            }
            return mJobScheduler;
        }
        if (Context.NOTIFICATION_SERVICE.equals(name)) {
            if (mNotificationManager == null) {
                mNotificationManager = HostSystemManagers.createNotificationManager(this);
            }
            return mNotificationManager;
        }
        if (Context.VIBRATOR_SERVICE.equals(name)) {
            if (mVibrator == null) {
                mVibrator = HostSystemManagers.createNullVibrator();
            }
            return mVibrator;
        }
        if (Context.VIBRATOR_MANAGER_SERVICE.equals(name)) {
            if (mVibratorManager == null) {
                mVibratorManager = HostSystemManagers.createVibratorManager(this);
            }
            return mVibratorManager;
        }
        if (Context.AUDIO_SERVICE.equals(name)) {
            if (mAudioManager == null) {
                try {
                    mAudioManager = android.media.AudioManager.class
                            .getConstructor(Context.class).newInstance(this);
                } catch (ReflectiveOperationException e) {
                    throw new IllegalStateException("Cannot create AudioManager", e);
                }
            }
            return mAudioManager;
        }
        if (Context.POWER_SERVICE.equals(name)) {
            if (mPowerManager == null) {
                mPowerManager = HostSystemManagers.createPowerManager(this, mMainLooper);
            }
            return mPowerManager;
        }
        if (Context.ALARM_SERVICE.equals(name)) {
            if (mAlarmManager == null) {
                mAlarmManager = HostSystemManagers.createAlarmManager(this);
            }
            return mAlarmManager;
        }
        if (Context.UI_MODE_SERVICE.equals(name)) {
            if (mUiModeManager == null) {
                mUiModeManager = HostSystemManagers.createUiModeManager(this);
            }
            return mUiModeManager;
        }
        if (Context.WALLPAPER_SERVICE.equals(name)) {
            if (mWallpaperManager == null) {
                mWallpaperManager = HostSystemManagers.createWallpaperManager(this, mMainLooper);
            }
            return mWallpaperManager;
        }
        if ("deviceidle".equals(name)) {
            if (mDeviceIdleManager == null) {
                mDeviceIdleManager = HostSystemManagers.createDeviceIdleManager(this);
            }
            return mDeviceIdleManager;
        }
        if ("power_exemption".equals(name)) {
            if (mPowerExemptionManager == null) {
                mPowerExemptionManager = HostSystemManagers.createPowerExemptionManager(this);
            }
            return mPowerExemptionManager;
        }
        if (Context.APPWIDGET_SERVICE.equals(name)) {
            if (mAppWidgetManager == null) {
                mAppWidgetManager = HostSystemManagers.createAppWidgetManager(this);
            }
            return mAppWidgetManager;
        }
        if (Context.ACCOUNT_SERVICE.equals(name)) {
            if (mAccountManager == null) {
                mAccountManager = HostSystemManagers.createAccountManager(this, mMainLooper);
            }
            return mAccountManager;
        }
        if (Context.CAMERA_SERVICE.equals(name)) {
            // Use CameraManager's own no-camera policy, including ID validation.
            if (mCameraManager == null) {
                try {
                    mCameraManager = android.hardware.camera2.CameraManager.class
                            .getConstructor(Context.class).newInstance(this);
                } catch (ReflectiveOperationException e) {
                    throw new IllegalStateException("Cannot create CameraManager", e);
                }
            }
            return mCameraManager;
        }
        if (Context.SENSOR_SERVICE.equals(name)) {
            if (mSensorManager == null) {
                mSensorManager = HostSystemManagers.createSensorManager(this, mMainLooper);
            }
            return mSensorManager;
        }
        if (Context.TELEPHONY_SUBSCRIPTION_SERVICE.equals(name)) {
            if (mSubscriptionManager == null)
                mSubscriptionManager = HostSystemManagers.createSubscriptionManager(this);
            return mSubscriptionManager;
        }
        if ("telephony_registry".equals(name)) {
            if (mTelephonyRegistryManager == null)
                mTelephonyRegistryManager = HostSystemManagers.createTelephonyRegistryManager(this);
            return mTelephonyRegistryManager;
        }
        if (Context.TELEPHONY_SERVICE.equals(name)) {
            if (mTelephonyManager == null) {
                mTelephonyManager = HostSystemManagers.createTelephonyManager(this);
            }
            return mTelephonyManager;
        }
        if ("profiling".equals(name)) {
            if (mProfilingManager == null) {
                mProfilingManager = HostSystemManagers.createProfilingManager(this);
            }
            return mProfilingManager;
        }
        if (Context.ACCESSIBILITY_SERVICE.equals(name)) {
            if (mAccessibilityManager == null) {
                try {
                    Method getInst = android.view.accessibility.AccessibilityManager.class
                            .getMethod("getInstance", Context.class);
                    mAccessibilityManager = getInst.invoke(null, this);
                } catch (Throwable t) {
                    System.err.println("[Artlet][HostContext] AccessibilityManager init failed: " + t);
                }
            }
            return mAccessibilityManager;
        }
        if (Context.CLIPBOARD_SERVICE.equals(name)) {
            if (mClipboardManager == null) {
                try {
                    java.lang.reflect.Constructor<?> ctor = android.content.ClipboardManager.class
                            .getDeclaredConstructor(Context.class, android.os.Handler.class);
                    ctor.setAccessible(true);
                    mClipboardManager = ctor.newInstance(this, new android.os.Handler(mMainLooper));
                } catch (Throwable t) {
                    System.err.println("[Artlet][HostContext] ClipboardManager init failed: " + t);
                }
            }
            return mClipboardManager;
        }
        if (Context.INPUT_METHOD_SERVICE.equals(name)) {
            if (mInputMethodManager == null) {
                try {
                    Method forCtx = android.view.inputmethod.InputMethodManager.class
                            .getMethod("forContext", Context.class);
                    mInputMethodManager = forCtx.invoke(null, this);
                } catch (Throwable t) {
                    System.err.println("[Artlet][HostContext] InputMethodManager init failed: " + t);
                }
            }
            return mInputMethodManager;
        }
        if (Context.DISPLAY_SERVICE.equals(name)) {
            if (mDisplayManager == null) {
                try {
                    java.lang.reflect.Constructor<?> ctor =
                            android.hardware.display.DisplayManager.class.getDeclaredConstructor(Context.class);
                    ctor.setAccessible(true);
                    mDisplayManager = (android.hardware.display.DisplayManager) ctor.newInstance(this);
                } catch (Throwable t) {
                    System.err.println("[Artlet][HostContext] DisplayManager init failed: " + t);
                }
            }
            return mDisplayManager;
        }
        if (Context.STORAGE_SERVICE.equals(name)) {
            if (mStorageManager == null) {
                mStorageManager = HostStorageServices.createStorageManager(this, mMainLooper);
            }
            return mStorageManager;
        }
        if (Context.STORAGE_STATS_SERVICE.equals(name)) {
            if (mStorageStatsManager == null) {
                mStorageStatsManager = HostStorageServices.createStorageStatsManager(this);
            }
            return mStorageStatsManager;
        }
        if (Context.DOWNLOAD_SERVICE.equals(name)) {
            if (mDownloadManager == null) {
                mDownloadManager = HostStorageServices.createDownloadManager(this);
            }
            return mDownloadManager;
        }
        if (Context.WIFI_SERVICE.equals(name)) {
            if (mWifiManager == null) {
                mWifiManager = HostServiceRegistry.createManager(this, name,
                        android.net.wifi.WifiManager.class, "android.net.wifi.IWifiManager");
            }
            return mWifiManager;
        }
        if (Context.LOCATION_SERVICE.equals(name)) {
            if (mLocationManager == null) {
                mLocationManager = HostServiceRegistry.createManager(this, name,
                        android.location.LocationManager.class, "android.location.ILocationManager");
            }
            return mLocationManager;
        }
        if (Context.BLUETOOTH_SERVICE.equals(name)) {
            if (mBluetoothManager == null) {
                try {
                    java.lang.reflect.Constructor<android.bluetooth.BluetoothManager> ctor =
                            android.bluetooth.BluetoothManager.class.getDeclaredConstructor(Context.class);
                    ctor.setAccessible(true);
                    mBluetoothManager = ctor.newInstance(this);
                } catch (ReflectiveOperationException e) {
                    throw new IllegalStateException("Cannot create BluetoothManager", e);
                }
            }
            return mBluetoothManager;
        }
        if ("autofill".equals(name)) {
            if (mAutofillManager == null) {
                try {
                    Class<?> iafCls = Class.forName("android.view.autofill.IAutoFillManager");
                    java.lang.reflect.Constructor<?> ctor = android.view.autofill.AutofillManager.class
                            .getDeclaredConstructor(Context.class, iafCls);
                    ctor.setAccessible(true);
                    mAutofillManager = ctor.newInstance(this, null);
                } catch (Throwable t) {
                    System.err.println("[Artlet][HostContext] AutofillManager init failed: " + t);
                }
            }
            return mAutofillManager;
        }
        return null;
    }

    @Override
    public String getSystemServiceName(Class<?> serviceClass) {
        if (serviceClass == android.app.KeyguardManager.class) return Context.KEYGUARD_SERVICE;
        if (serviceClass == android.hardware.input.InputManager.class) return Context.INPUT_SERVICE;
        if (serviceClass == android.hardware.usb.UsbManager.class) return Context.USB_SERVICE;
        if (serviceClass == android.content.pm.ShortcutManager.class) return Context.SHORTCUT_SERVICE;
        if (serviceClass == android.media.MediaRouter.class) return Context.MEDIA_ROUTER_SERVICE;
        if (serviceClass == android.media.session.MediaSessionManager.class) {
            return Context.MEDIA_SESSION_SERVICE;
        }
        if (serviceClass == android.net.nsd.NsdManager.class) return Context.NSD_SERVICE;
        if (serviceClass == android.os.BatteryManager.class) return Context.BATTERY_SERVICE;
        if (serviceClass != null && "android.app.voiceinteraction.VoiceInteractionManager".equals(
                serviceClass.getName())) return HostDeviceServices.VOICE;
        String compatService = HostCompatServices.serviceNameFor(serviceClass);
        if (compatService != null) return compatService;
        if (serviceClass == LayoutInflater.class) return Context.LAYOUT_INFLATER_SERVICE;
        if (serviceClass == WindowManager.class) return Context.WINDOW_SERVICE;
        if (serviceClass == android.hardware.display.DisplayManager.class) return Context.DISPLAY_SERVICE;
        if (serviceClass == ActivityManager.class) return Context.ACTIVITY_SERVICE;
        if (serviceClass == android.app.LocaleManager.class) return Context.LOCALE_SERVICE;
        if (serviceClass == android.app.AppOpsManager.class) return Context.APP_OPS_SERVICE;
        if (serviceClass == android.os.UserManager.class) return Context.USER_SERVICE;
        if (serviceClass == android.content.RestrictionsManager.class) return Context.RESTRICTIONS_SERVICE;
        if (serviceClass == android.net.ConnectivityManager.class) return Context.CONNECTIVITY_SERVICE;
        if (serviceClass == android.app.job.JobScheduler.class) return Context.JOB_SCHEDULER_SERVICE;
        if (serviceClass == android.app.NotificationManager.class) return Context.NOTIFICATION_SERVICE;
        if (serviceClass == android.os.Vibrator.class) return Context.VIBRATOR_SERVICE;
        if (serviceClass == android.os.VibratorManager.class) return Context.VIBRATOR_MANAGER_SERVICE;
        if (serviceClass == android.media.AudioManager.class) return Context.AUDIO_SERVICE;
        if (serviceClass == android.os.PowerManager.class) return Context.POWER_SERVICE;
        if (serviceClass == android.app.AlarmManager.class) return Context.ALARM_SERVICE;
        if (serviceClass == android.app.UiModeManager.class) return Context.UI_MODE_SERVICE;
        if (serviceClass == android.app.WallpaperManager.class) return Context.WALLPAPER_SERVICE;
        if (serviceClass == android.appwidget.AppWidgetManager.class) return Context.APPWIDGET_SERVICE;
        if (serviceClass == android.accounts.AccountManager.class) return Context.ACCOUNT_SERVICE;
        if (serviceClass == android.hardware.SensorManager.class) return Context.SENSOR_SERVICE;
        if (serviceClass == android.hardware.camera2.CameraManager.class) return Context.CAMERA_SERVICE;
        if (serviceClass == android.os.storage.StorageManager.class) return Context.STORAGE_SERVICE;
        if (serviceClass == android.app.usage.StorageStatsManager.class) return Context.STORAGE_STATS_SERVICE;
        if (serviceClass == android.app.DownloadManager.class) return Context.DOWNLOAD_SERVICE;
        if (serviceClass == android.net.wifi.WifiManager.class) return Context.WIFI_SERVICE;
        if (serviceClass == android.location.LocationManager.class) return Context.LOCATION_SERVICE;
        if (serviceClass == android.bluetooth.BluetoothManager.class) return Context.BLUETOOTH_SERVICE;
        if (serviceClass == android.telephony.TelephonyManager.class) return Context.TELEPHONY_SERVICE;
        if (serviceClass == android.telephony.SubscriptionManager.class) return Context.TELEPHONY_SUBSCRIPTION_SERVICE;
        if (serviceClass != null) {
            String cn = serviceClass.getName();
            if ("android.nfc.NfcManager".equals(cn)) return Context.NFC_SERVICE;
            if ("android.telephony.TelephonyRegistryManager".equals(cn)) return "telephony_registry";
            if ("android.os.DeviceIdleManager".equals(cn)) return "deviceidle";
            if ("android.os.PowerExemptionManager".equals(cn)) return "power_exemption";
            if ("android.os.ProfilingManager".equals(cn)) return "profiling";
        }
        if (serviceClass == android.view.accessibility.AccessibilityManager.class) {
            return Context.ACCESSIBILITY_SERVICE;
        }
        if (serviceClass == android.content.ClipboardManager.class) {
            return Context.CLIPBOARD_SERVICE;
        }
        if (serviceClass == android.view.inputmethod.InputMethodManager.class) {
            return Context.INPUT_METHOD_SERVICE;
        }
        if (serviceClass == android.view.autofill.AutofillManager.class) {
            return "autofill";
        }
        return null;
    }

    @Override
    public boolean isRestricted() {
        return false;
    }

    @Override
    public boolean isUiContext() {
        return true;
    }

    public int getDisplayId() {
        return Display.DEFAULT_DISPLAY;
    }

    @Override
    public Display getDisplay() {
        return mDisplay;
    }

    // Hidden ContextWrapper method invoked by PhoneWindow/DecorContext.
    public Display getDisplayNoVerify() {
        return mDisplay;
    }

    // Hidden ContextWrapper method invoked by DecorContext.
    public void updateDisplay(int displayId) {
        // Single default display.
    }

    @Override
    public Context createConfigurationContext(Configuration overrideConfiguration) {
        return this;
    }

    @Override
    public Context createDisplayContext(Display display) {
        return this;
    }

    @Override
    public Context createWindowContext(int type, Bundle options) {
        return createWindowContext(mDisplay, type, options);
    }

    @Override
    public Context createWindowContext(Display display, int type, Bundle options) {
        if (display == null) throw new NullPointerException("display");
        if (display.getDisplayId() != getDisplayId()) {
            throw new IllegalArgumentException("Unsupported display " + display.getDisplayId());
        }
        HostContext context = new HostContext(this, mStorageRoot, mDeviceProtectedStorage,
                mPackageNameOverride, mResources, mAppInfo, false);
        context.mWindowContextToken = new android.os.Binder();
        return context;
    }

    public android.os.IBinder getWindowContextToken() {
        return mWindowContextToken;
    }

    @Override
    public Context createDeviceContext(int deviceId) {
        return this;
    }

    @Override
    public Context createPackageContext(String packageName, int flags)
            throws PackageManager.NameNotFoundException {
        if (mState.packageName.equals(packageName)) {
            return this;
        }
        if ("android".equals(packageName)) {
            File sysRoot = new File(mState.guestDataDir,
                    mDeviceProtectedStorage ? ".system_android_ctx_de" : ".system_android_ctx");
            sysRoot.mkdirs();
            ApplicationInfo sysInfo = mPackageManager.getApplicationInfo("android", 0);
            sysInfo.dataDir = sysRoot.getAbsolutePath();
            sysInfo.deviceProtectedDataDir = new File(mState.guestDataDir, ".system_android_ctx_de").getAbsolutePath();
            return new HostContext(this, sysRoot, mDeviceProtectedStorage,
                    "android", Resources.getSystem(), sysInfo, /*isolateAppContext=*/true);
        }
        throw new PackageManager.NameNotFoundException("Application package " + packageName + " not found");
    }

    @Override
    public Context createDeviceProtectedStorageContext() {
        if (mDeviceProtectedStorage) return this;
        if ("android".equals(mPackageNameOverride)) {
            File sysDe = new File(mState.guestDataDir, ".system_android_ctx_de");
            sysDe.mkdirs();
            return new HostContext(this, sysDe, true, "android", mResources, mAppInfo, true);
        }
        return new HostContext(this, mState.guestDeviceProtectedDataDir(), true,
                mPackageNameOverride, null, null, false);
    }

    // Hidden ContextWrapper method.
    public Context createCredentialProtectedStorageContext() {
        if (!mDeviceProtectedStorage) return this;
        if ("android".equals(mPackageNameOverride)) {
            File sysCe = new File(mState.guestDataDir, ".system_android_ctx");
            sysCe.mkdirs();
            return new HostContext(this, sysCe, false, "android", mResources, mAppInfo, true);
        }
        return new HostContext(this, mState.guestDataDir, false,
                mPackageNameOverride, null, null, false);
    }

    @Override
    public boolean isDeviceProtectedStorage() {
        return mDeviceProtectedStorage;
    }

    // Hidden ContextWrapper method.
    public boolean isCredentialProtectedStorage() {
        return !mDeviceProtectedStorage;
    }

    @Override
    public int getDeviceId() {
        return Context.DEVICE_ID_DEFAULT;
    }

    @Override
    public File getDataDir() {
        mStorageRoot.mkdirs();
        return mStorageRoot;
    }

    @Override
    public File getFilesDir() {
        return storageSubDir("files");
    }

    @Override
    public File getCacheDir() {
        return storageSubDir("cache");
    }

    @Override
    public File getCodeCacheDir() {
        return storageSubDir("code_cache");
    }

    @Override
    public File getNoBackupFilesDir() {
        return storageSubDir("no_backup");
    }

    @Override
    public File getDir(String name, int mode) {
        String safe = (name == null || name.isEmpty()) ? "default" : name.replace('/', '_');
        return storageSubDir("app_" + safe);
    }

    @Override
    public File getExternalFilesDir(String type) {
        return mState.guestExternalFilesDir(type);
    }

    @Override
    public File[] getExternalFilesDirs(String type) {
        return new File[]{mState.guestExternalFilesDir(type)};
    }

    @Override
    public File getExternalCacheDir() {
        return mState.guestExternalCacheDir();
    }

    @Override
    public File[] getExternalCacheDirs() {
        return new File[]{mState.guestExternalCacheDir()};
    }

    @Override
    public File getObbDir() {
        return mState.guestObbDir();
    }

    @Override
    public File[] getObbDirs() {
        return new File[]{mState.guestObbDir()};
    }

    @SuppressWarnings("deprecation")
    @Override
    public File[] getExternalMediaDirs() {
        return new File[]{mState.guestExternalMediaDir()};
    }
}
