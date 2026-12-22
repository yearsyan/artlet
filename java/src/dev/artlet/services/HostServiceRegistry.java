package dev.artlet.services;

import android.content.ComponentName;
import android.content.Intent;
import android.content.IntentSender;
import android.os.Binder;
import android.os.IBinder;
import android.os.IInterface;
import android.view.Display;

import dev.artlet.window.HostContext;

import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;

/**
 * Zero-/dev/binder in-process ServiceManager registry.
 * Populates ServiceManager.sCache and replaces ServiceManager.sServiceManager with a local
 * IServiceManager proxy so Android framework service lookups never touch a kernel Binder driver.
 */
public final class HostServiceRegistry {
    public static final Object UNHANDLED = new Object();

    /** Only an explicit guest policy decision counts as a denial. Unexpected
     * SecurityExceptions raised by a backend still count as errors. */
    static final class AccessDenied extends SecurityException {
        AccessDenied(String message) { super(message); }
    }

    // Distinguish a deliberate null/constant result from a successful operation and
    // from UNHANDLED (the type-based fallback). Never pass the marker to Android.
    static final Object NO_OP = new Result(TelemetryLog.Tier.NO_OP, null);

    static Object partial(Object value) {
        return value == UNHANDLED ? value : new Result(TelemetryLog.Tier.PARTIAL, value);
    }

    private static final class Result {
        final TelemetryLog.Tier tier;
        final Object value;
        Result(TelemetryLog.Tier tier, Object value) {
            this.tier = tier;
            this.value = value;
        }
    }

    public interface ActivityManagerBridge {
        int startActivity(IBinder resultTo, String resultWho, Intent intent, int requestCode);
        boolean finishActivity(IBinder token, int resultCode, Intent resultData);
        void onBackPressed(IBinder token, Object requestFinishCallback);
        boolean isTopOfTask(IBinder token);
        boolean setTranslucent(IBinder token, boolean translucent);
        int getTaskForActivity(IBinder token, boolean onlyRoot);
        void startActivityFromContext(Intent intent);
        HostContext applicationContext();
        boolean sendActivityResult(IBinder token, String who, int requestCode, int resultCode, Intent data);
        boolean isForeground();
        boolean stopServiceToken(ComponentName name, IBinder token, int startId);
        android.app.ActivityManager.RecentTaskInfo getRecentTaskInfo();
        android.app.ActivityManager.RunningTaskInfo getRunningTaskInfo(boolean keepIntentExtra);
        void finishTask();
    }

    private static final ConcurrentHashMap<String, IBinder> SERVICES = new ConcurrentHashMap<>();
    private static volatile ActivityManagerBridge sActivityManagerBridge;
    private static volatile boolean sInstalled = false;
    private static HostPendingIntents sPendingIntents;
    private static volatile DeviceState sDeviceState = null;
    private static volatile Object sCurrentDisplayInfo = null;
    private static volatile float sDisplayRefreshHz = 60.0f;
    private static final java.util.concurrent.CopyOnWriteArrayList<Object> sDisplayCallbacks =
            new java.util.concurrent.CopyOnWriteArrayList<>();
    private static volatile android.content.ClipData sClipboardPrimary = null;
    private static final java.util.concurrent.CopyOnWriteArrayList<Object> sClipboardListeners =
            new java.util.concurrent.CopyOnWriteArrayList<>();
    public static final int DEVICE_ID_VIRTUAL_MOUSE = 2;

    private HostServiceRegistry() {}

    public static void setActivityManagerBridge(ActivityManagerBridge bridge) {
        sActivityManagerBridge = bridge;
    }

    public static ActivityManagerBridge getActivityManagerBridge() {
        return sActivityManagerBridge;
    }

    public static void startIntentSender(IntentSender sender, Intent fillIn, int mask, int values)
            throws IntentSender.SendIntentException {
        try {
            Object target = IntentSender.class.getMethod("getTarget").invoke(sender);
            if (sPendingIntents.start(target, fillIn, mask, values) < 0) {
                throw new IntentSender.SendIntentException();
            }
        } catch (ReflectiveOperationException e) {
            throw new IntentSender.SendIntentException(e);
        }
    }

    public static void releaseActivityResults(IBinder token) {
        if (sPendingIntents != null) sPendingIntents.releaseActivity(token);
    }

    public static void releaseClients() {
        if (sPendingIntents != null) sPendingIntents.clear();
        HostContentService.clear();
        HostInputMethodService.clear();
        HostAudioService.clear();
        HostStorageServices.clear();
        HostWifiService.clear();
        HostLocationService.clear();
        HostBluetoothService.clear();
        HostCameraService.clear();
        HostDeviceServices.clear();
        HostCompatServices.clear();
        HostProcessState.finish();
        VirtualDeviceConfig.clear();
        HostContentResolver.shutdownBuiltinProviders();
    }

    public static synchronized void install(DeviceState state) throws Exception {
        if (sInstalled) {
            return;
        }

        // Install Android's full default MimeMap (debian.mime.types + android.mime.types bundled
        // in framework.jar), matching RuntimeInit.commonInit(). Without this, libcore's fallback
        // MimeMap only contains 6 test entries and MimeTypeMap.getMimeTypeFromExtension("xml"/"png"/"svg"/"webp")
        // returns null, breaking Coil ResourceUriFetcher VectorDrawable loading and ContentResolver MIME lookups.
        try {
            Class<?> mimeMapCls = Class.forName("libcore.content.type.MimeMap");
            Class<?> factoryCls = Class.forName("android.content.type.DefaultMimeMapFactory");
            Method createMethod = factoryCls.getMethod("create");
            Method setSupplier = mimeMapCls.getMethod("setDefaultSupplier", java.util.function.Supplier.class);
            java.util.function.Supplier<Object> supplier = () -> {
                try {
                    return createMethod.invoke(null);
                } catch (Throwable t) {
                    throw new RuntimeException("DefaultMimeMapFactory.create() failed", t);
                }
            };
            setSupplier.invoke(null, supplier);
        } catch (Throwable ignored) {
            // Optional on bare libcore probes without framework.jar.
        }

        // Disable cross-process IPC PropertyInvalidatedCache so DisplayManager/PackageManager
        // queries go directly to our in-process service facades without touching native IPC cache.
        try {
            Class<?> picCls = Class.forName("android.app.PropertyInvalidatedCache");
            picCls.getMethod("disableForTestMode").invoke(null);
        } catch (Throwable ignored) {
            // Optional across Android versions.
        }

        // Synchronize Android 17 ApplicationSharedMemory + ValueAnimator duration scale with
        // Settings.Global.animator_duration_scale (0.0f), matching AOSP ActivityThread /
        // WindowManagerGlobal so framework ValueAnimators (e.g. RippleAnimationSession's 32s
        // noise loop) settle deterministically without hanging wait-idle.
        try {
            float animScale = HostContentResolver.getAnimatorDurationScale();
            try {
                Class<?> asmCls = Class.forName("com.android.internal.os.ApplicationSharedMemory");
                Object asm = asmCls.getMethod("getInstance").invoke(null);
                if (asm != null) {
                    asmCls.getMethod("setCurrentAnimatorScale", float.class).invoke(asm, animScale);
                }
            } catch (Throwable ignored) {
                // Optional across Android API levels.
            }
            Method setDurScale = android.animation.ValueAnimator.class.getMethod("setDurationScale", float.class);
            setDurScale.invoke(null, animScale);
        } catch (Throwable ignored) {
            // Optional across Android versions.
        }

        // Install a no-op IProtoLog instance so framework ProtoLog calls (e.g. ImeTracker on
        // EditText.showSoftInput) never invoke unregistered native Perfetto DataSource JNI.
        try {
            Class<?> protoLogCls = Class.forName("com.android.internal.protolog.ProtoLog");
            Class<?> iProtoLogCls = Class.forName("com.android.internal.protolog.common.IProtoLog");
            Field ctrlField = protoLogCls.getDeclaredField("sController");
            ctrlField.setAccessible(true);
            Object ctrl = ctrlField.get(null);
            if (ctrl != null) {
                Object noopProtoLog = Proxy.newProxyInstance(
                        iProtoLogCls.getClassLoader(),
                        new Class<?>[]{iProtoLogCls},
                        (proxy, method, args) -> defaultValueFor(method.getReturnType()));
                Field instField = ctrl.getClass().getDeclaredField("mProtoLogInstance");
                instField.setAccessible(true);
                instField.set(ctrl, noopProtoLog);
            }
        } catch (Throwable ignored) {
            // Optional across Android versions.
        }

        // Disable Perfetto-backed ImeTracing on Host ART so InputMethodManager.showSoftInput()
        // never invokes unregistered Perfetto DataSource native JNI.
        try {
            Class<?> imeTracingCls = Class.forName("com.android.internal.inputmethod.ImeTracing");
            Class<?> implCls = Class.forName("com.android.internal.inputmethod.ImeTracingPerfettoImpl");
            Class<?> unsafeCls = Class.forName("sun.misc.Unsafe");
            Field uField = unsafeCls.getDeclaredField("theUnsafe");
            uField.setAccessible(true);
            Object unsafe = uField.get(null);
            Object stubTracing = unsafeCls.getMethod("allocateInstance", Class.class).invoke(unsafe, implCls);
            Field cntField = implCls.getDeclaredField("mTracingSessionsCount");
            cntField.setAccessible(true);
            cntField.set(stubTracing, new java.util.concurrent.atomic.AtomicInteger(0));
            Field sInst = imeTracingCls.getDeclaredField("sInstance");
            sInst.setAccessible(true);
            sInst.set(null, stubTracing);
        } catch (Throwable ignored) {
            // Optional across Android versions.
        }

        // Seed SQLiteGlobal.sDefaultPageSize from dataDir's real filesystem block size so
        // SQLiteGlobal.getDefaultPageSize() never calls StatFs("/data") on desktop Linux hosts.
        try {
            Class<?> sgCls = Class.forName("android.database.sqlite.SQLiteGlobal");
            Field psField = sgCls.getDeclaredField("sDefaultPageSize");
            psField.setAccessible(true);
            int blockSize = 4096;
            if (state.dataDir != null && state.dataDir.exists()) {
                int fsBlock = new android.os.StatFs(state.dataDir.getAbsolutePath()).getBlockSize();
                if (fsBlock >= 512 && fsBlock <= 65536) {
                    blockSize = fsBlock;
                }
            }
            psField.setInt(null, blockSize);
        } catch (Throwable ignored) {
            // Optional across Android API levels.
        }

        // Core local AIDL facades required for View / PhoneWindow / Activity bootstrap.
        registerLocalAidlService("window", "android.view.IWindowManager", (proxy, method, args) -> {
            String name = method.getName();
            if ("isKeyguardLocked".equals(name)) return VirtualDeviceConfig.get().keyguardLocked;
            if ("isKeyguardSecure".equals(name)) return VirtualDeviceConfig.get().keyguardSecure;
            if ("hasNavigationBar".equals(name)) {
                return Boolean.TRUE;
            }
            if ("getCurrentAnimatorScale".equals(name)) {
                return HostContentResolver.getAnimatorDurationScale();
            }
            if ("getAnimationScale".equals(name)) {
                int which = (args != null && args.length >= 1 && args[0] instanceof Integer)
                        ? (Integer) args[0]
                        : -1;
                return which == 2 ? HostContentResolver.getAnimatorDurationScale() : 0.0f;
            }
            if ("getAnimationScales".equals(name)) {
                return new float[]{0.0f, 0.0f, HostContentResolver.getAnimatorDurationScale()};
            }
            if ("getBaseDisplayDensity".equals(name) || "getInitialDisplayDensity".equals(name)) {
                return state.densityDpi;
            }
            return UNHANDLED;
        });

        sPendingIntents = new HostPendingIntents(state);
        registerLocalAidlService("activity", "android.app.IActivityManager", (proxy, method, args) -> {
            String name = method.getName();
            if (name.contains("IntentSender")) return sPendingIntents.invoke(method, args);
            if ("stopServiceToken".equals(name)) {
                ActivityManagerBridge am = sActivityManagerBridge;
                return am != null && am.stopServiceToken(
                        (ComponentName) args[0], (IBinder) args[1], (Integer) args[2]);
            }
            if ("isUserAMonkey".equals(name)) {
                return Boolean.FALSE;
            }
            if ("getProcessesInErrorState".equals(name)) return HostProcessState.errors();
            if ("getHistoricalProcessExitReasons".equals(name)) {
                return HostProcessState.history(method, args);
            }
            if ("getRunningAppProcesses".equals(name)) {
                ActivityManagerBridge am = sActivityManagerBridge;
                int importance = (am != null && am.isForeground())
                        ? android.app.ActivityManager.RunningAppProcessInfo.IMPORTANCE_FOREGROUND
                        : android.app.ActivityManager.RunningAppProcessInfo.IMPORTANCE_CACHED;
                String procName = state.getProcessName();
                android.app.ActivityManager.RunningAppProcessInfo info =
                        new android.app.ActivityManager.RunningAppProcessInfo(
                                procName,
                                android.os.Process.myPid(),
                                new String[]{state.packageName});
                info.uid = state.logicalUid;
                info.importance = importance;
                return java.util.Collections.singletonList(info);
            }
            if ("getMyMemoryState".equals(name)
                    && args != null && args.length >= 1
                    && args[0] instanceof android.app.ActivityManager.RunningAppProcessInfo) {
                ActivityManagerBridge am = sActivityManagerBridge;
                int importance = (am != null && am.isForeground())
                        ? android.app.ActivityManager.RunningAppProcessInfo.IMPORTANCE_FOREGROUND
                        : android.app.ActivityManager.RunningAppProcessInfo.IMPORTANCE_CACHED;
                android.app.ActivityManager.RunningAppProcessInfo out =
                        (android.app.ActivityManager.RunningAppProcessInfo) args[0];
                out.processName = state.getProcessName();
                out.pid = android.os.Process.myPid();
                out.uid = state.logicalUid;
                out.importance = importance;
                out.pkgList = new String[]{state.packageName};
                return null;
            }
            if ("getProcessMemoryInfo".equals(name) && args != null && args[0] instanceof int[]) {
                int[] pids = (int[]) args[0];
                android.os.Debug.MemoryInfo[] result = new android.os.Debug.MemoryInfo[pids.length];
                for (int i = 0; i < pids.length; ++i) {
                    result[i] = new android.os.Debug.MemoryInfo();
                    if (pids[i] == android.os.Process.myPid()) {
                        android.os.Debug.getMemoryInfo(result[i]);
                    }
                }
                return result;
            }
            if ("getMemoryInfo".equals(name)
                    && args != null && args.length >= 1
                    && args[0] instanceof android.app.ActivityManager.MemoryInfo) {
                android.app.ActivityManager.MemoryInfo out =
                        (android.app.ActivityManager.MemoryInfo) args[0];
                long[] mem = state.readMemoryInfoBytes();
                out.totalMem = mem[0];
                out.availMem = mem[1];
                out.threshold = Math.max(128L * 1024L * 1024L, mem[0] / 16L);
                out.lowMemory = out.availMem < out.threshold;
                return null;
            }
            return UNHANDLED;
        });

        sDeviceState = state;
        sDisplayRefreshHz = dev.artlet.window.HostVsyncScheduler.getRefreshRateHz();
        sCurrentDisplayInfo = createHostDisplayInfo(state, sDisplayRefreshHz);
        registerLocalAidlService("display", "android.hardware.display.IDisplayManager", (proxy, method, args) -> {
            String name = method.getName();
            if ("getOverlaySupport".equals(name)) {
                return method.getReturnType().getMethod("getDefault").invoke(null);
            }
            if ("getDisplayInfo".equals(name)) {
                return sCurrentDisplayInfo;
            }
            if ("getDisplayIds".equals(name)) {
                return new int[]{Display.DEFAULT_DISPLAY};
            }
            if ("getWifiDisplayStatus".equals(name)) {
                // The default WifiDisplayStatus reports no wireless display support.
                return method.getReturnType().getConstructor().newInstance();
            }
            if (("registerCallback".equals(name) || "registerCallbackWithEventMask".equals(name))
                    && args != null && args.length >= 1 && args[0] != null) {
                sDisplayCallbacks.addIfAbsent(args[0]);
                return null;
            }
            return UNHANDLED;
        });

        final Object activityClientController = createLocalAidlInterface(
                "android.app.IActivityClientController", (proxy, method, args) -> {
                    String name = method.getName();
                    ActivityManagerBridge am = sActivityManagerBridge;
                    if ("finishActivity".equals(name) && args != null && args.length >= 3 && am != null) {
                        IBinder token = (args[0] instanceof IBinder) ? (IBinder) args[0] : null;
                        int code = (args[1] instanceof Integer) ? (Integer) args[1] : 0;
                        Intent data = (args[2] instanceof Intent) ? (Intent) args[2] : null;
                        return am.finishActivity(token, code, data);
                    }
                    if ("onBackPressed".equals(name) && args != null && args.length >= 1 && am != null) {
                        IBinder token = (args[0] instanceof IBinder) ? (IBinder) args[0] : null;
                        Object cb = args.length >= 2 ? args[1] : null;
                        am.onBackPressed(token, cb);
                        return null;
                    }
                    if (("convertToTranslucent".equals(name) || "convertFromTranslucent".equals(name))
                            && args != null && args.length > 0 && args[0] instanceof IBinder && am != null) {
                        return am.setTranslucent((IBinder) args[0], "convertToTranslucent".equals(name));
                    }
                    if ("isTopOfTask".equals(name) && args != null && args.length >= 1 && am != null) {
                        IBinder token = (args[0] instanceof IBinder) ? (IBinder) args[0] : null;
                        return am.isTopOfTask(token);
                    }
                    if ("getTaskForActivity".equals(name) && args != null && args.length >= 2 && am != null) {
                        IBinder token = (args[0] instanceof IBinder) ? (IBinder) args[0] : null;
                        boolean onlyRoot = (args[1] instanceof Boolean) && (Boolean) args[1];
                        return am.getTaskForActivity(token, onlyRoot);
                    }
                    if ("getDisplayId".equals(name)) {
                        return Display.DEFAULT_DISPLAY;
                    }
                    return UNHANDLED;
                });

        final IBinder appTaskBinder = createLocalAidlBinder("android.app.IAppTask", (proxy, method, args) -> {
            String name = method.getName();
            ActivityManagerBridge am = sActivityManagerBridge;
            if ("getTaskInfo".equals(name)) {
                return am != null ? am.getRecentTaskInfo() : null;
            }
            if ("finishAndRemoveTask".equals(name)) {
                if (am != null) am.finishTask();
                return null;
            }
            if ("moveToFront".equals(name) || "setExcludeFromRecents".equals(name)) {
                return null;
            }
            if ("startActivity".equals(name) && args != null && args.length >= 4) {
                if (am != null && args[3] instanceof Intent) {
                    return am.startActivity(null, null, (Intent) args[3], -1);
                }
                return -92;  // ActivityManager.START_CLASS_NOT_FOUND
            }
            return UNHANDLED;
        });

        registerLocalAidlService("activity_task", "android.app.IActivityTaskManager", (proxy, method, args) -> {
            String name = method.getName();
            if ("startActivityIntentSender".equals(name)) return sPendingIntents.invoke(method, args);
            if ("isInLockTaskMode".equals(name)) {
                return Boolean.FALSE;
            }
            if ("getActivityClientController".equals(name)) {
                return activityClientController;
            }
            if ("getAppTasks".equals(name)) {
                String callingPkg = (args != null && args.length >= 1 && args[0] instanceof String)
                        ? (String) args[0] : null;
                if (callingPkg != null && !callingPkg.isEmpty() && !state.packageName.equals(callingPkg)) {
                    return java.util.Collections.emptyList();
                }
                ActivityManagerBridge am = sActivityManagerBridge;
                if (am == null || am.getRecentTaskInfo() == null) {
                    return java.util.Collections.emptyList();
                }
                return java.util.Collections.singletonList(appTaskBinder);
            }
            if ("getTasks".equals(name)) {
                int maxNum = (args != null && args.length >= 1 && args[0] instanceof Integer)
                        ? (Integer) args[0] : 0;
                boolean keepIntentExtra = (args != null && args.length >= 3 && args[2] instanceof Boolean)
                        && (Boolean) args[2];
                int displayId = (args != null && args.length >= 4 && args[3] instanceof Integer)
                        ? (Integer) args[3] : -1;
                if (maxNum <= 0 || (displayId != -1 && displayId != Display.DEFAULT_DISPLAY)) {
                    return java.util.Collections.emptyList();
                }
                ActivityManagerBridge am = sActivityManagerBridge;
                android.app.ActivityManager.RunningTaskInfo info =
                        am != null ? am.getRunningTaskInfo(keepIntentExtra) : null;
                return info != null
                        ? java.util.Collections.singletonList(info)
                        : java.util.Collections.emptyList();
            }
            if ("getRecentTasks".equals(name)) {
                int maxNum = (args != null && args.length >= 1 && args[0] instanceof Integer)
                        ? (Integer) args[0] : 0;
                int userId = (args != null && args.length >= 3 && args[2] instanceof Integer)
                        ? (Integer) args[2] : 0;
                java.util.List<android.app.ActivityManager.RecentTaskInfo> list =
                        java.util.Collections.emptyList();
                if (maxNum > 0 && (userId == 0 || userId == -2)) {
                    ActivityManagerBridge am = sActivityManagerBridge;
                    android.app.ActivityManager.RecentTaskInfo info =
                            am != null ? am.getRecentTaskInfo() : null;
                    if (info != null) {
                        list = java.util.Collections.singletonList(info);
                    }
                }
                return method.getReturnType().getConstructor(java.util.List.class).newInstance(list);
            }
            if (("startActivity".equals(name) || "startActivityAsUser".equals(name))
                    && args != null && args.length >= 8) {
                ActivityManagerBridge am = sActivityManagerBridge;
                if (am != null) {
                    Intent intent = (args[3] instanceof Intent) ? (Intent) args[3] : null;
                    IBinder resultTo = (args[5] instanceof IBinder) ? (IBinder) args[5] : null;
                    String resultWho = (args[6] instanceof String) ? (String) args[6] : null;
                    int requestCode = (args[7] instanceof Integer) ? (Integer) args[7] : -1;
                    return am.startActivity(resultTo, resultWho, intent, requestCode);
                }
            }
            return UNHANDLED;
        });

        final Object virtualKeyboard = state.applicationOnly ? null : createVirtualKeyboardDevice();
        final Object virtualMouse = state.applicationOnly ? null : createVirtualMouseDevice();
        registerLocalAidlService("input", "android.hardware.input.IInputManager", (proxy, method, args) -> {
            String name = method.getName();
            if ("getInputDeviceIds".equals(name)) {
                if (virtualKeyboard == null && virtualMouse == null) return new int[0];
                if (virtualMouse != null && virtualKeyboard != null) {
                    return new int[]{android.view.KeyCharacterMap.VIRTUAL_KEYBOARD, DEVICE_ID_VIRTUAL_MOUSE};
                }
                return virtualKeyboard != null
                        ? new int[]{android.view.KeyCharacterMap.VIRTUAL_KEYBOARD}
                        : new int[]{DEVICE_ID_VIRTUAL_MOUSE};
            }
            if ("getInputDevice".equals(name)) {
                int id = (args != null && args.length >= 1 && args[0] instanceof Integer)
                        ? (Integer) args[0]
                        : android.view.KeyCharacterMap.VIRTUAL_KEYBOARD;
                if (id == DEVICE_ID_VIRTUAL_MOUSE && virtualMouse != null) {
                    return virtualMouse;
                }
                return id == android.view.KeyCharacterMap.VIRTUAL_KEYBOARD ? virtualKeyboard : null;
            }
            if ("isInputDeviceEnabled".equals(name)) {
                int id = (Integer) args[0];
                return (id == DEVICE_ID_VIRTUAL_MOUSE && virtualMouse != null)
                        || (id == android.view.KeyCharacterMap.VIRTUAL_KEYBOARD && virtualKeyboard != null);
            }
            // The guest input set is fixed for the life of this process.
            if ("registerInputDevicesChangedListener".equals(name)) return null;
            // No input_native_boot override. Framework VelocityTracker uses its default strategy.
            if ("getVelocityTrackerStrategy".equals(name)) return null;
            return UNHANDLED;
        });

        registerLocalAidlService("accessibility", "android.view.accessibility.IAccessibilityManager",
                (proxy, method, args) -> {
                    String name = method.getName();
                    if ("addClient".equals(name)) {
                        return 0L;
                    }
                    if ("getEnabledAccessibilityServiceList".equals(name)
                            || "getInstalledAccessibilityServiceList".equals(name)) {
                        return HostCompatServices.emptyOrUnhandled(method);
                    }
                    return UNHANDLED;
                });

        registerLocalAidlService("clipboard", "android.content.IClipboard", (proxy, method, args) -> {
            String name = method.getName();
            if ("setPrimaryClip".equals(name) && args != null && args.length > 0
                    && args[0] instanceof android.content.ClipData) {
                android.content.ClipData clip = (android.content.ClipData) args[0];
                sClipboardPrimary = clip;
                String plain = extractClipPlainText(clip);
                try {
                    dev.artlet.bootstrap.NativeBridge.nativeSetHostClipboardText(plain != null ? plain : "");
                } catch (Throwable ignored) {
                    // Standalone Java test without NativeBridge.
                }
                notifyClipboardListeners();
                return null;
            }
            if ("getPrimaryClip".equals(name)) {
                return getPrimaryClipSynced();
            }
            if ("hasPrimaryClip".equals(name)) {
                return getPrimaryClipSynced() != null;
            }
            if ("hasClipboardText".equals(name)) {
                android.content.ClipData clip = getPrimaryClipSynced();
                String txt = extractClipPlainText(clip);
                return txt != null && !txt.isEmpty();
            }
            if ("getPrimaryClipDescription".equals(name)) {
                android.content.ClipData clip = getPrimaryClipSynced();
                return clip != null ? clip.getDescription() : null;
            }
            if ("clearPrimaryClip".equals(name)) {
                sClipboardPrimary = null;
                try {
                    dev.artlet.bootstrap.NativeBridge.nativeSetHostClipboardText("");
                } catch (Throwable ignored) {
                    // Standalone Java test.
                }
                notifyClipboardListeners();
                return null;
            }
            if ("addPrimaryClipChangedListener".equals(name) && args != null && args.length > 0 && args[0] != null) {
                sClipboardListeners.addIfAbsent(args[0]);
                return null;
            }
            if ("removePrimaryClipChangedListener".equals(name) && args != null && args.length > 0 && args[0] != null) {
                sClipboardListeners.remove(args[0]);
                return null;
            }
            return UNHANDLED;
        });

        VirtualDeviceConfig.install(state);
        HostProcessState.start(state);
        HostDeviceServices.install();
        HostCompatServices.install();
        registerLocalAidlService(android.content.Context.SHORTCUT_SERVICE,
                HostShortcutService.INTERFACE, new HostShortcutService(state));
        registerLocalAidlService("package", "android.content.pm.IPackageManager", HostPackageBinder::invoke);
        registerLocalAidlService("permissionmgr", "android.permission.IPermissionManager",
                (proxy, method, args) -> HostPackageBinder.invokePermission(state, method, args));
        HostStorageServices.install(state);
        HostWifiService.install(state);
        HostLocationService.install(state);
        HostBluetoothService.install(state);
        HostCameraService.install(state);
        HostAudioService.publishVolumes();
        registerLocalAidlService("audio", "android.media.IAudioService", HostAudioService::invoke);
        registerLocalAidlService(android.content.Context.MEDIA_ROUTER_SERVICE,
                "android.media.IMediaRouterService", HostAudioService::route);
        HostNetworkController.install();
        registerLocalAidlService("connectivity", "android.net.IConnectivityManager",
                HostNetworkController::handleConnectivityServiceCall);
        HostSystemManagers.registerAll();
        HostWebViewSupport.install(state);

        registerLocalAidlService("input_method", "com.android.internal.view.IInputMethodManager",
                HostInputMethodService::invoke);
        registerLocalAidlService("autofill", "android.view.autofill.IAutoFillManager", null);
        registerLocalAidlService("content", "android.content.IContentService", HostContentService::invoke);
        registerLocalAidlService("platform_compat", "com.android.internal.compat.IPlatformCompat",
                HostPackageBinder::invokeCompat);

        Class<?> smClass = Class.forName("android.os.ServiceManager");
        Field cacheField = smClass.getDeclaredField("sCache");
        cacheField.setAccessible(true);
        @SuppressWarnings("unchecked")
        Map<String, IBinder> cache = (Map<String, IBinder>) cacheField.get(null);
        cache.putAll(SERVICES);

        Class<?> ismClass = Class.forName("android.os.IServiceManager");
        Class<?> serviceClass = Class.forName("android.os.Service");
        Class<?> swmClass = Class.forName("android.os.ServiceWithMetadata");
        Method swmFactory = serviceClass.getMethod("serviceWithMetadata", swmClass);
        Field swmServiceField = swmClass.getField("service");

        Object ismProxy = Proxy.newProxyInstance(
                ismClass.getClassLoader(),
                new Class<?>[]{ismClass},
                (proxy, method, args) -> {
                    String name = method.getName();
                    if ("getService2".equals(name) || "checkService2".equals(name)) {
                        String svcName = (args != null && args.length > 0) ? String.valueOf(args[0]) : "";
                        IBinder b = SERVICES.get(svcName);
                        TelemetryLog.lookup("ServiceManager", svcName, b);
                        Object swm = swmClass.getDeclaredConstructor().newInstance();
                        swmServiceField.set(swm, b);
                        return swmFactory.invoke(null, swm);
                    }
                    if ("getService".equals(name) || "checkService".equals(name)) {
                        String svcName = (args != null && args.length > 0) ? String.valueOf(args[0]) : "";
                        IBinder b = SERVICES.get(svcName);
                        TelemetryLog.lookup("ServiceManager", svcName, b);
                        return b;
                    }
                    if ("addService".equals(name) && args != null && args.length >= 2) {
                        SERVICES.put(String.valueOf(args[0]), (IBinder) args[1]);
                        return null;
                    }
                    if ("listServices".equals(name)) {
                        return serviceNames();
                    }
                    TelemetryLog.record(TelemetryLog.Tier.STUB_DEFAULT, "IServiceManager", name);
                    return defaultValueFor(method.getReturnType());
                });

        Field smField = smClass.getDeclaredField("sServiceManager");
        smField.setAccessible(true);
        smField.set(null, ismProxy);
        sInstalled = true;
    }

    public static String[] serviceNames() {
        String[] names = SERVICES.keySet().toArray(new String[0]);
        java.util.Arrays.sort(names);
        return names;
    }

    public static IBinder registerLocalAidlService(String serviceName,
                                                   String interfaceName,
                                                   InvocationHandler custom) throws Exception {
        IBinder binder = createLocalAidlBinder(interfaceName, custom);
        SERVICES.put(serviceName, binder);
        if (sInstalled) {
            Class<?> smClass = Class.forName("android.os.ServiceManager");
            Field cacheField = smClass.getDeclaredField("sCache");
            cacheField.setAccessible(true);
            @SuppressWarnings("unchecked")
            Map<String, IBinder> cache = (Map<String, IBinder>) cacheField.get(null);
            cache.put(serviceName, binder);
        }
        return binder;
    }

    /** Framework managers normally constructed by ContextImpl from a local AIDL binder. */
    public static <T> T createManager(android.content.Context context, String service,
                                      Class<T> type, String interfaceName) {
        try {
            Class<?> iface = Class.forName(interfaceName);
            IBinder binder = SERVICES.get(service);
            IInterface local = binder != null ? binder.queryLocalInterface(interfaceName) : null;
            if (local == null) throw new IllegalStateException("Missing local service " + service);
            java.lang.reflect.Constructor<T> ctor =
                    type.getDeclaredConstructor(android.content.Context.class, iface);
            ctor.setAccessible(true);
            return ctor.newInstance(context, local);
        } catch (ReflectiveOperationException e) {
            throw new IllegalStateException("Cannot construct " + service, e);
        }
    }

    public static Object createHostDisplayInfo(DeviceState state) throws Exception {
        return createHostDisplayInfo(state, sDisplayRefreshHz);
    }

    public static Object createHostDisplayInfo(DeviceState state, float refreshHz) throws Exception {
        float hz = (refreshHz >= 15.0f && refreshHz <= 360.0f) ? refreshHz : 60.0f;
        Class<?> infoCls = Class.forName("android.view.DisplayInfo");
        Object info = infoCls.getDeclaredConstructor().newInstance();
        infoCls.getField("displayId").setInt(info, Display.DEFAULT_DISPLAY);
        infoCls.getField("logicalWidth").setInt(info, state.widthPx);
        infoCls.getField("logicalHeight").setInt(info, state.heightPx);
        infoCls.getField("appWidth").setInt(info, state.widthPx);
        infoCls.getField("appHeight").setInt(info, state.heightPx);
        infoCls.getField("logicalDensityDpi").setInt(info, state.densityDpi);
        infoCls.getField("physicalXDpi").setFloat(info, (float) state.densityDpi);
        infoCls.getField("physicalYDpi").setFloat(info, (float) state.densityDpi);
        try {
            int rot = state.widthPx > state.heightPx
                    ? android.view.Surface.ROTATION_90
                    : android.view.Surface.ROTATION_0;
            infoCls.getField("rotation").setInt(info, rot);
        } catch (Throwable ignored) {
            // Optional across Android versions.
        }
        infoCls.getField("state").setInt(info, Display.STATE_ON);
        infoCls.getField("name").set(info, "ArtletDisplay");

        // Populate Display.Mode with live refresh rate so DisplayInfo.getRefreshRate() and
        // Choreographer match the host display cadence.
        Display.Mode mode = null;
        for (Constructor<?> c : Display.Mode.class.getDeclaredConstructors()) {
            Class<?>[] pt = c.getParameterTypes();
            if (pt.length == 4 && pt[0] == int.class && pt[1] == int.class
                    && pt[2] == int.class && pt[3] == float.class) {
                c.setAccessible(true);
                mode = (Display.Mode) c.newInstance(1, state.widthPx, state.heightPx, hz);
                break;
            }
        }
        if (mode != null) {
            infoCls.getField("modeId").setInt(info, 1);
            infoCls.getField("defaultModeId").setInt(info, 1);
            infoCls.getField("supportedModes").set(info, new Display.Mode[]{mode});
        }

        // Populate Android 17 Adaptive Refresh Rate (ARR) / frame-rate voting fields so
        // View.votePreferredFrameRate() -> Display.getFrameRateVelocityMapping() /
        // Display.getSuggestedFrameRate() never NPE during hardware-accelerated scrolling.
        try {
            infoCls.getField("renderFrameRate").setFloat(info, hz);
        } catch (Throwable ignored) {
            // Optional across Android API levels.
        }
        try {
            infoCls.getField("supportedRefreshRates").set(info, new float[]{hz});
        } catch (Throwable ignored) {
            // Optional across Android API levels.
        }
        try {
            infoCls.getField("frameRateVelocityMapping").set(info, java.util.Collections.emptyList());
        } catch (Throwable ignored) {
            // Optional across Android API levels.
        }
        try {
            Class<?> rateCls = Class.forName("android.view.FrameRateCategoryRate");
            Constructor<?> rateCtor = rateCls.getDeclaredConstructor(float.class, float.class);
            rateCtor.setAccessible(true);
            infoCls.getField("frameRateCategoryRate").set(info, rateCtor.newInstance(hz, hz));
        } catch (Throwable ignored) {
            // Optional across Android API levels.
        }
        return info;
    }

    /**
     * Rebuilds the live DisplayInfo after a freeform display resize / DPI change, clears
     * Android's DisplayManagerGlobal cache, and notifies registered DisplayListeners.
     */
    public static void updateDisplayGeometry(DeviceState state) {
        if (state == null) {
            return;
        }
        sDeviceState = state;
        try {
            sCurrentDisplayInfo = createHostDisplayInfo(state, sDisplayRefreshHz);
        } catch (Throwable ignored) {
            return;
        }
        clearDisplayManagerGlobalCache();
        int eventFlag = 2;  // DisplayManagerGlobal.EVENT_DISPLAY_CHANGED
        try {
            Class<?> dmgCls = Class.forName("android.hardware.display.DisplayManagerGlobal");
            eventFlag = dmgCls.getField("EVENT_DISPLAY_CHANGED").getInt(null);
        } catch (Throwable ignored) {
            // Fallback to standard constant.
        }
        notifyDisplayCallbacks(eventFlag);
    }

    private static void clearDisplayManagerGlobalCache() {
        try {
            Class<?> dmgCls = Class.forName("android.hardware.display.DisplayManagerGlobal");
            Object dmg = dmgCls.getMethod("getInstance").invoke(null);
            if (dmg != null) {
                try {
                    Field cacheField = dmgCls.getDeclaredField("mDisplayInfoCache");
                    cacheField.setAccessible(true);
                    Object cache = cacheField.get(dmg);
                    if (cache != null) {
                        cache.getClass().getMethod("clear").invoke(cache);
                    }
                } catch (Throwable ignored) {
                    // Optional across Android versions.
                }
            }
        } catch (Throwable ignored) {
            // Optional across Android versions.
        }
    }

    private static void notifyDisplayCallbacks(int eventFlag) {
        for (Object cb : sDisplayCallbacks) {
            if (cb == null) continue;
            try {
                Method onEvt = cb.getClass().getMethod("onDisplayEvent", int.class, int.class);
                onEvt.setAccessible(true);
                onEvt.invoke(cb, Display.DEFAULT_DISPLAY, eventFlag);
            } catch (Throwable ignored) {
                // Best-effort listener notification.
            }
        }
    }

    /**
     * Rebuilds the live DisplayInfo with the updated refresh rate, invalidates Android's
     * DisplayManagerGlobal cache, and notifies registered IDisplayManagerCallback listeners.
     */
    public static void updateDisplayRefreshRate(float refreshHz) {
        float hz = (refreshHz >= 15.0f && refreshHz <= 360.0f) ? refreshHz : 60.0f;
        if (Math.abs(hz - sDisplayRefreshHz) < 0.01f && sCurrentDisplayInfo != null) {
            return;
        }
        sDisplayRefreshHz = hz;
        DeviceState state = sDeviceState;
        if (state == null) {
            return;
        }
        try {
            sCurrentDisplayInfo = createHostDisplayInfo(state, hz);
        } catch (Throwable ignored) {
            return;
        }
        clearDisplayManagerGlobalCache();
        int eventFlag = 1 << 3;  // DisplayManagerGlobal.EVENT_DISPLAY_REFRESH_RATE_CHANGED (API 37)
        try {
            Class<?> dmgCls = Class.forName("android.hardware.display.DisplayManagerGlobal");
            eventFlag = dmgCls.getField("EVENT_DISPLAY_REFRESH_RATE_CHANGED").getInt(null);
        } catch (Throwable ignored) {
            // Fallback to API 37 constant.
        }
        notifyDisplayCallbacks(eventFlag);
    }

    private static Object createVirtualKeyboardDevice() {
        try {
            Method obtainEmpty = android.view.KeyCharacterMap.class.getMethod("obtainEmptyMap", int.class);
            Object kcm = obtainEmpty.invoke(null, android.view.KeyCharacterMap.VIRTUAL_KEYBOARD);
            Class<?> builderCls = Class.forName("android.view.InputDevice$Builder");
            Object builder = builderCls.getDeclaredConstructor().newInstance();
            builderCls.getMethod("setId", int.class).invoke(builder, android.view.KeyCharacterMap.VIRTUAL_KEYBOARD);
            builderCls.getMethod("setName", String.class).invoke(builder, "ArtletVirtualKeyboard");
            builderCls.getMethod("setSources", int.class).invoke(builder, android.view.InputDevice.SOURCE_KEYBOARD);
            builderCls.getMethod("setKeyboardType", int.class)
                    .invoke(builder, android.view.InputDevice.KEYBOARD_TYPE_ALPHABETIC);
            builderCls.getMethod("setKeyCharacterMap", android.view.KeyCharacterMap.class).invoke(builder, kcm);
            return builderCls.getMethod("build").invoke(builder);
        } catch (Throwable t) {
            System.err.println("[Artlet][Input] Warning creating virtual keyboard InputDevice: " + t);
            return null;
        }
    }

    private static Object createVirtualMouseDevice() {
        try {
            Class<?> builderCls = Class.forName("android.view.InputDevice$Builder");
            Object builder = builderCls.getDeclaredConstructor().newInstance();
            builderCls.getMethod("setId", int.class).invoke(builder, DEVICE_ID_VIRTUAL_MOUSE);
            builderCls.getMethod("setName", String.class).invoke(builder, "ArtletVirtualMouse");
            builderCls.getMethod("setSources", int.class)
                    .invoke(builder, android.view.InputDevice.SOURCE_MOUSE
                            | android.view.InputDevice.SOURCE_TOUCHSCREEN);
            return builderCls.getMethod("build").invoke(builder);
        } catch (Throwable t) {
            System.err.println("[Artlet][Input] Warning creating virtual mouse InputDevice: " + t);
            return null;
        }
    }

    /**
     * Called from C++ when the host OS desktop clipboard updates (e.g. SDL_EVENT_CLIPBOARD_UPDATE).
     * Updates Android's primary clip without echoing back to C++.
     */
    public static void onHostClipboardChanged(String text) {
        if (text == null || text.isEmpty()) {
            return;
        }
        String existing = extractClipPlainText(sClipboardPrimary);
        if (text.equals(existing)) {
            return;
        }
        sClipboardPrimary = android.content.ClipData.newPlainText("host", text);
        notifyClipboardListeners();
    }

    private static android.content.ClipData getPrimaryClipSynced() {
        try {
            String hostText = dev.artlet.bootstrap.NativeBridge.nativeGetHostClipboardText();
            if (hostText != null && !hostText.isEmpty()) {
                String current = extractClipPlainText(sClipboardPrimary);
                if (!hostText.equals(current)) {
                    sClipboardPrimary = android.content.ClipData.newPlainText("host", hostText);
                }
            }
        } catch (Throwable ignored) {
            // Standalone Java test without NativeBridge.
        }
        return sClipboardPrimary;
    }

    private static String extractClipPlainText(android.content.ClipData clip) {
        if (clip == null || clip.getItemCount() <= 0) {
            return null;
        }
        android.content.ClipData.Item item = clip.getItemAt(0);
        if (item == null) {
            return null;
        }
        CharSequence cs = item.getText();
        if (cs != null) {
            return cs.toString();
        }
        if (item.getUri() != null) {
            return item.getUri().toString();
        }
        return null;
    }

    private static void notifyClipboardListeners() {
        for (Object listener : sClipboardListeners) {
            if (listener == null) continue;
            try {
                Method m = listener.getClass().getMethod("dispatchPrimaryClipChanged");
                m.setAccessible(true);
                m.invoke(listener);
            } catch (Throwable ignored) {
                // Best-effort clipboard listener callback.
            }
        }
    }

    public static Object createLocalAidlInterface(final String ifaceName,
                                                  final InvocationHandler custom) throws Exception {
        IBinder binder = createLocalAidlBinder(ifaceName, custom);
        return binder.queryLocalInterface(ifaceName);
    }

    public static IBinder createLocalAidlBinder(final String ifaceName,
                                                final InvocationHandler custom) throws Exception {
        final Class<?> iface = Class.forName(ifaceName);
        TelemetryLog.registerAidl(iface);
        final Binder binder = new Binder();
        IInterface owner = (IInterface) Proxy.newProxyInstance(
                iface.getClassLoader(),
                new Class<?>[]{iface},
                (proxy, method, args) -> {
                    String name = method.getName();
                    if ("asBinder".equals(name)) return binder;
                    if ("toString".equals(name)) return "ArtletLocal(" + ifaceName + ")";
                    if ("hashCode".equals(name)) return System.identityHashCode(binder);
                    if ("equals".equals(name)) return args != null && args.length == 1 && args[0] == proxy;
                    Object value;
                    try {
                        value = custom == null ? UNHANDLED : custom.invoke(proxy, method, args);
                    } catch (AccessDenied denied) {
                        TelemetryLog.aidl(TelemetryLog.Tier.DENIED, method);
                        throw denied;
                    } catch (Throwable error) {
                        TelemetryLog.aidl(TelemetryLog.Tier.ERROR, method);
                        throw error;
                    }
                    if (value == UNHANDLED) {
                        TelemetryLog.aidl(TelemetryLog.Tier.STUB_DEFAULT, method);
                        return defaultValueFor(method.getReturnType());
                    }
                    if (value instanceof Result) {
                        Result result = (Result) value;
                        TelemetryLog.aidl(result.tier, method);
                        return result.value;
                    }
                    TelemetryLog.aidl(TelemetryLog.Tier.HANDLED, method);
                    return value;
                });
        // Keep local lookup, getInterfaceDescriptor() and INTERFACE_TRANSACTION
        // consistent. Clients also use this name as a Parcel interface token.
        binder.attachInterface(owner, ifaceName);
        return binder;
    }

    public static Object defaultValueFor(Class<?> rt) {
        if (!rt.isPrimitive() || rt == void.class) return null;
        if (rt == boolean.class) return Boolean.FALSE;
        if (rt == int.class) return 0;
        if (rt == long.class) return 0L;
        if (rt == float.class) return 0f;
        if (rt == double.class) return 0d;
        if (rt == short.class) return (short) 0;
        if (rt == byte.class) return (byte) 0;
        if (rt == char.class) return '\0';
        return null;
    }
}
