package dev.artlet.bootstrap;

import android.app.AppComponentFactory;
import android.app.Application;
import android.app.Instrumentation;
import android.content.ComponentName;
import android.content.ContentProvider;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageManager;
import android.content.pm.ProviderInfo;
import android.content.res.AssetManager;
import android.content.res.Configuration;
import android.content.res.Resources;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.util.DisplayMetrics;
import android.view.Choreographer;

import dalvik.system.PathClassLoader;

import dev.artlet.app.ArtletProcess;
import dev.artlet.services.DeviceState;
import dev.artlet.services.HostContentResolver;
import dev.artlet.services.HostNetworkController;
import dev.artlet.services.HostProcfs;
import dev.artlet.services.HostUserServices;
import dev.artlet.services.HostPackageManager;
import dev.artlet.services.HostServiceRegistry;
import dev.artlet.services.TelemetryLog;
import dev.artlet.window.HostContext;
import dev.artlet.window.HostHardwareRenderer;
import dev.artlet.window.HostViewRoot;
import dev.artlet.window.HostVsyncScheduler;

import java.io.File;
import java.lang.ref.WeakReference;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicLong;

/**
 * Authoritative host-side Android runtime bootstrap inside Host ART.
 * Initializes ArtletProcess (Application, DeviceState, PackageManager, ActivityThread,
 * ContentProviders in descending initOrder, and single-Task HostActivityManager) and bridges
 * live touch/gesture/key/text input, View + Compose SemanticsOwner inspection, Controlled clock
 * pumping, and graded wait-idle synchronization to C++ ControlServer.
 */
public final class ArtletBootstrap {
    // Matches artlet_idle_mode_t in include/artlet/runtime_api.h
    public static final int IDLE_MAIN = 0;
    public static final int IDLE_FRAME = 1;
    public static final int IDLE_UI = 2;
    public static final int IDLE_TEST = 3;
    public static final int IDLE_STABLE = 4;

    // Matches artlet::runtime::TouchAction in src/runtime/backend.hpp
    public static final int TOUCH_DOWN = 0;
    public static final int TOUCH_MOVE = 1;
    public static final int TOUCH_UP = 2;
    public static final int TOUCH_CANCEL = 3;

    private static volatile Looper sMainLooper;
    private static volatile Handler sMainHandler;
    private static volatile ArtletProcess sProcess;
    private static final AtomicBoolean sStopping = new AtomicBoolean(false);
    private static final AtomicLong sRuntimeErrorSeq = new AtomicLong(0L);
    private static final AtomicLong sCompletedInputSeq = new AtomicLong(0L);
    private static final AtomicLong sActiveGestureToken = new AtomicLong(0L);
    // Exact set of input sequences that finished dispatching on the main Looper and are awaiting
    // either a covering framebuffer commit or an explicit clean/teardown acknowledgement.
    private static final java.util.TreeSet<Long> sAwaitingCommitSeqs = new java.util.TreeSet<>();
    private static volatile String sLastRuntimeError = "";

    private ArtletBootstrap() {}

    /**
     * Highest input sequence whose dispatch has finished on the main Looper (or whose synthetic
     * multi-step gesture has reached ACTION_UP / root-change cancellation) and is eligible for
     * native framebuffer acknowledgement.
     */
    public static long getCompletedInputSeq() {
        return sCompletedInputSeq.get();
    }

    private static void recordCompletedInputSeq(long seq) {
        if (seq > 0L) {
            sCompletedInputSeq.accumulateAndGet(seq, Math::max);
            synchronized (sAwaitingCommitSeqs) {
                sAwaitingCommitSeqs.add(seq);
            }
        }
    }

    public static boolean isAwaitingCommitSeq(long seq) {
        synchronized (sAwaitingCommitSeqs) {
            return sAwaitingCommitSeqs.contains(seq);
        }
    }

    public static long[] peekAwaitingInputSeqs() {
        synchronized (sAwaitingCommitSeqs) {
            if (sAwaitingCommitSeqs.isEmpty()) {
                return null;
            }
            long[] out = new long[sAwaitingCommitSeqs.size()];
            int i = 0;
            for (Long v : sAwaitingCommitSeqs) {
                out[i++] = v;
            }
            return out;
        }
    }

    public static void clearAwaitingInputSeqs(long[] committed) {
        if (committed == null || committed.length == 0) return;
        synchronized (sAwaitingCommitSeqs) {
            for (long v : committed) {
                sAwaitingCommitSeqs.remove(v);
            }
        }
    }

    public static void ackAwaitingInputSeqs() {
        long[] drained;
        synchronized (sAwaitingCommitSeqs) {
            if (sAwaitingCommitSeqs.isEmpty()) {
                return;
            }
            drained = new long[sAwaitingCommitSeqs.size()];
            int i = 0;
            for (Long v : sAwaitingCommitSeqs) {
                drained[i++] = v;
            }
            sAwaitingCommitSeqs.clear();
        }
        try {
            NativeBridge.nativeAckInputSeqs(drained);
        } catch (Throwable ignored) {
            // Standalone probe without NativeBridge.
        }
    }

    /**
     * Records an uncaught app/lifecycle exception and notifies the native C++ ControlServer
     * immediately so control RPCs, wait-idle, status, and exit codes report the failure clearly.
     */
    public static void reportUncaughtError(String source, Throwable t) {
        TelemetryLog.failure(t);
        Throwable root = t;
        if (root instanceof java.lang.reflect.InvocationTargetException && root.getCause() != null) {
            root = root.getCause();
        }
        String cls = root != null ? root.getClass().getName() : "Throwable";
        String msg = (root != null && root.getMessage() != null) ? root.getMessage() : "";
        String detail = msg.isEmpty() ? cls : (cls + ": " + msg);
        System.err.println("[Artlet][APP_ERROR][" + source + "] " + detail);
        if (root != null) {
            root.printStackTrace(System.err);
        }
        sLastRuntimeError = detail;
        sRuntimeErrorSeq.incrementAndGet();
        try {
            NativeBridge.nativeOnRuntimeError(source != null ? source : "unknown", detail);
        } catch (Throwable ignored) {
            // Native bridge might not be registered in standalone Java probes.
        }
    }

    public static String compatibilityReport() {
        return TelemetryLog.report();
    }

    public static String[] listSystemServices() {
        return HostServiceRegistry.serviceNames();
    }

    public static void runApk(String apkPath,
                              String entryActivity,
                              String dataDirPath,
                              int width,
                              int height,
                              int dpi,
                              int logicalUid,
                              boolean controlledClock) {
        TelemetryLog.begin();
        sStopping.set(false);
        sRuntimeErrorSeq.set(0L);
        sCompletedInputSeq.set(0L);
        sActiveGestureToken.set(0L);
        synchronized (sAwaitingCommitSeqs) {
            sAwaitingCommitSeqs.clear();
        }
        sLastRuntimeError = "";
        Thread.setDefaultUncaughtExceptionHandler((thread, throwable) ->
                reportUncaughtError("thread:" + (thread != null ? thread.getName() : "unknown"), throwable));
        try {
            if (Looper.getMainLooper() == null) {
                Looper.prepareMainLooper();
            }
            sMainLooper = Looper.getMainLooper();
            sMainHandler = new Handler(sMainLooper);
            HostVsyncScheduler.attachToMainLooper(sMainLooper, sMainHandler, controlledClock);
            HostVsyncScheduler.refreshDiagFlag();

            File dataDir = new File(dataDirPath != null && !dataDirPath.isEmpty() ? dataDirPath : "/tmp");
            if (!dataDir.exists()) {
                dataDir.mkdirs();
            }

            // 1. Load framework-res.apk + target APK into a fresh AssetManager.
            NativeBridge.markStartup("looper_ready");
            Resources.getSystem();
            AssetManager assets = AssetManager.class.getDeclaredConstructor().newInstance();
            int apkCookie = 0;
            if (apkPath != null && !apkPath.isEmpty()) {
                Method addAssetPath = AssetManager.class.getMethod("addAssetPath", String.class);
                apkCookie = (Integer) addAssetPath.invoke(assets, apkPath);
            }

            if (apkCookie <= 0) {
                throw new IllegalArgumentException("Cannot open APK assets: " + apkPath);
            }

            NativeBridge.markStartup("assets_ready");
            // 2. Resolve the entry point and local activity intent filters.
            ApkManifestParser.ParsedManifest manifest = ApkManifestParser.parse(assets, apkCookie);
            TelemetryLog.setPackage(manifest.packageName);
            NativeBridge.nativeSetRequiredGlEsVersion(manifest.requiredGlEsVersion);
            boolean applicationOnly = Boolean.getBoolean("artlet.application_only");
            if (Boolean.getBoolean("artlet.offscreen_activity") &&
                    manifest.resolveActivityClass(null).isEmpty()) {
                if (entryActivity != null && !entryActivity.isEmpty()) {
                    throw new IllegalArgumentException("APK declares no Activity. Run without --entry");
                }
                applicationOnly = true;
            }
            DeviceState deviceState = new DeviceState(
                    width, height, dpi, logicalUid, dataDir, manifest.packageName, apkPath, applicationOnly);
            String activityClassName = applicationOnly ? "" : manifest.resolveActivityClass(entryActivity);
            if (!applicationOnly && (activityClassName == null || activityClassName.isEmpty())) {
                throw new IllegalArgumentException(
                        "No launchable Activity found in APK manifest and no --entry specified");
            }

            NativeBridge.markStartup("manifest_ready");
            // There is no zygote on the host. Read the pack's rules before guest
            // filesystem redirection or any application classes are installed.
            com.android.internal.compat.CompatibilityRules.loadSystemRules();
            // 3. Install in-process ServiceManager and minimal AIDL service facades (zero /dev/binder).
            HostServiceRegistry.install(deviceState);

            DisplayMetrics dm = deviceState.createDisplayMetrics();
            Configuration cfg = deviceState.createConfiguration();
            // This process has no ActivityThread.handleBindApplication to seed
            // system metrics. Image loaders may cache them in static initializers
            // before the first Activity is attached or a resize is delivered.
            Resources.getSystem().updateConfiguration(cfg, dm);
            @SuppressWarnings("deprecation")
            Resources appResources = new Resources(assets, dm, cfg);
            new HostUserServices(deviceState, cfg, appResources).install();

            NativeBridge.markStartup("services_ready");
            // 4. Join APK preparation BEFORE locking down the guest VFS so extracted DEX and
            //    native libraries under <data-dir>/host/code/ finish writing cleanly and can be
            //    mounted strictly read-only before any guest code loads.
            String primaryAbi = android.os.Build.SUPPORTED_64_BIT_ABIS.length > 0
                    ? android.os.Build.SUPPORTED_64_BIT_ABIS[0]
                    : "x86_64";
            ApkCodeCache prepared = ApkCodeCache.take(apkPath, dataDir, primaryAbi);
            String nativeLibPath = prepared.guestLibrarySearchPath(
                    deviceState.guestApkPath, deviceState.guestNativeLibraryDir(primaryAbi));
            NativeBridge.markStartup("native_libs_ready");
            ApkCodeCache.DexFiles dex = prepared.awaitDex();
            NativeBridge.markStartup("dex_files_ready");

            // Lock down the guest VFS & install AppSecrets before creating the app ClassLoader.
            HostProcfs.install(deviceState);
            // Switch guest-visible Java path properties from host bootstrap directories to
            // canonical Android storage paths once the VFS mounts are active.
            System.setProperty("java.io.tmpdir", deviceState.guestCacheDir().getPath());
            System.setProperty("user.home", deviceState.guestDataDir.getPath());
            System.setProperty("user.dir", deviceState.guestDataDir.getPath());
            // Select providers only after the VFS has accepted read-only plugin
            // mounts and before any application class can affect discovery.
            dev.artlet.services.HostWebViewSupport.install(deviceState);

            ClassLoader appClassLoader = createAppLoader(apkPath, deviceState.guestApkPath, nativeLibPath, dex);
            bindResourceClassLoader(appResources, appClassLoader);
            Thread.currentThread().setContextClassLoader(appClassLoader);

            NativeBridge.markStartup("classloader_ready");
            int appThemeResId = manifest.effectiveThemeResId();
            if (appThemeResId == 0) {
                appThemeResId = android.R.style.Theme_Material_Light_NoActionBar;
            }

            HostContext appContext = new HostContext(
                    deviceState, appResources, appClassLoader, sMainLooper, null, appThemeResId);
            // Mirror ActivityThread.handleBindApplication. No per-app overrides or
            // statsd logging, so the platform evaluates its own target SDK gates.
            long[] empty = new long[0];
            android.app.AppCompatCallbacks.install(empty, empty, empty, false,
                    appContext.getApplicationInfo().targetSdkVersion);
            installNetworkSecurityConfig(appContext);
            HostPackageManager sharedPm = appContext.getHostPackageManager();
            dev.artlet.services.HostWebViewSupport.seedPackageInfo(sharedPm);

            // Seed process identity BEFORE loading Application or invoking attachBaseContext(),
            // matching ActivityThread.handleBindApplication() so SDKs inspecting processName early
            // see the true manifest processName.
            String processName = appContext.getApplicationInfo().processName;
            deviceState.setProcessName(processName);
            HostProcfs.setProcessName(deviceState.getProcessName());
            if (processName != null && !processName.isEmpty()) {
                setField(android.os.Process.class, null, "sArgV0", processName);
            }

            NativeBridge.markStartup("context_ready");
            // 5. Resolve provider metadata and install real android.app.ActivityThread BEFORE
            //    loading AppComponentFactory or invoking Application.attachBaseContext(), matching
            //    ActivityThread.handleBindApplication() so Application.getProcessName() and
            //    ActivityThread.currentProcessName()/currentPackageName() are valid from the very
            //    first line of guest code.
            ApplicationInfo appInfo = appContext.getApplicationInfo();
            NativeBridge.nativeSetApplicationTargetSdk(appInfo.targetSdkVersion);
            ArtletInstrumentation instr = new ArtletInstrumentation();

            // Use Android's own ProviderInfo, including URI grants, permissions,
            // typed metadata and path patterns. Never instantiate a catalog APK's classes.
            ProviderInfo[] declared = sharedPm.getPackageInfo(manifest.packageName,
                    PackageManager.GET_PROVIDERS | PackageManager.GET_META_DATA
                            | PackageManager.GET_URI_PERMISSION_PATTERNS).providers;
            List<ProviderInfo> providerInfos = new ArrayList<>();
            if (declared != null) {
                for (ProviderInfo info : declared) {
                    if (info.enabled && (info.multiprocess || processName.equals(info.processName))) {
                        providerInfos.add(info);
                    }
                }
                providerInfos.sort((a, b) -> Integer.compare(b.initOrder, a.initOrder));
            }

            NativeBridge.markStartup("provider_info_ready");
            Object activityThread = installActivityThread(
                    null, appContext, instr, processName, providerInfos);

            // 6. Resolve android:appComponentFactory (Android 9+ standard component/ClassLoader factory)
            //    BEFORE instantiating Application or ContentProviders, matching LoadedApk.createAppFactory().
            AppComponentFactory appFactory = createAppComponentFactory(appClassLoader, appInfo);
            ClassLoader factoryCl = appFactory.instantiateClassLoader(appClassLoader, appInfo);
            if (factoryCl != null && factoryCl != appClassLoader) {
                appClassLoader = factoryCl;
                bindResourceClassLoader(appResources, appClassLoader);
                appContext.setClassLoader(appClassLoader);
                Thread.currentThread().setContextClassLoader(appClassLoader);
            }
            appContext.setAppComponentFactory(appFactory);
            instr.setAppComponentFactory(appFactory);

            // 7. Instantiate Application via AppComponentFactory, bind mInitialApplication, and
            //    attach base context (before ContentProviders, matching Android).
            Application app;
            String appName = appInfo.className;
            if (appName != null && !appName.isEmpty()) {
                app = appFactory.instantiateApplication(appClassLoader, appName);
            } else {
                app = new Application();
            }
            setField(activityThread.getClass(), activityThread, "mInitialApplication", app);
            Object appLoadedApk = bindAppLoadedApk(
                    activityThread, app, appInfo, appClassLoader, appResources, appFactory);
            appContext.setApplicationContext(app);
            if (appLoadedApk != null) {
                appContext.setLoadedApk(appLoadedApk);
            }
            Method appAttach = Application.class.getDeclaredMethod("attach", Context.class);
            appAttach.setAccessible(true);
            appAttach.invoke(app, appContext);
            if (appLoadedApk != null) {
                setField(Application.class, app, "mLoadedApk", appLoadedApk);
            }
            HostNetworkController.setBroadcastContext(app);

            NativeBridge.markStartup("application_attached");

            // 8. Build ArtletProcess & bind HostActivityManager into HostServiceRegistry.
            ArtletProcess process = new ArtletProcess(
                    deviceState, manifest, app, appContext, appResources, cfg,
                    appClassLoader, appFactory, sharedPm, instr, activityThread, sMainLooper, sMainHandler);
            sProcess = process;
            HostServiceRegistry.setActivityManagerBridge(process.activityManager);

            NativeBridge.markStartup("process_ready");
            // 9. Install & initialize APK ContentProviders via AppComponentFactory in descending
            //    initOrder BEFORE Application.onCreate().
            for (ProviderInfo pi : providerInfos) {
                try {
                    ContentProvider provider = appFactory.instantiateProvider(appClassLoader, pi.name);
                    if (provider == null) {
                        continue;
                    }
                    provider.attachInfo(app, pi);
                    HostContentResolver.registerLocalProvider(pi.authority, provider);
                } catch (Throwable t) {
                    System.err.println("[Artlet][Provider] Failed to init " + pi.name + ": " + t);
                    t.printStackTrace(System.err);
                    throw t;
                }
            }

            NativeBridge.markStartup("providers_ready");
            // 10. Call Application.onCreate() after ContentProviders are attached.
            app.onCreate();

            NativeBridge.markStartup("application_created");
            // 11. Launch initial root Activity inside single-Task HostActivityManager.
            if (!applicationOnly) {
                Intent launchIntent = new Intent(Intent.ACTION_MAIN);
                launchIntent.addCategory(Intent.CATEGORY_LAUNCHER);
                launchIntent.setComponent(new ComponentName(manifest.packageName, activityClassName));
                process.activityManager.launchInitialActivity(activityClassName, launchIntent);
            } else {
                process.activityManager.notifyNativeDisplayChanged();
            }

            String appLabel = "";
            try {
                CharSequence cs = sharedPm.getApplicationLabel(appInfo);
                if (cs != null) {
                    appLabel = cs.toString().replaceAll("[\\r\\n\\t]+", " ").trim();
                }
                if ((appLabel.isEmpty() || appLabel.equals(manifest.packageName))
                        && activityClassName != null && !activityClassName.isEmpty()) {
                    CharSequence actLabel = sharedPm.getActivityInfo(
                            new ComponentName(manifest.packageName, activityClassName), 0)
                            .loadLabel(sharedPm);
                    if (actLabel != null) {
                        String cleaned = actLabel.toString().replaceAll("[\\r\\n\\t]+", " ").trim();
                        if (!cleaned.isEmpty()) appLabel = cleaned;
                    }
                }
            } catch (Throwable ignored) {
            }

            NativeBridge.nativeOnReady(manifest.packageName, activityClassName, appLabel);
            boolean wantsIcon = false;
            try {
                wantsIcon = NativeBridge.nativeWantsAppIcon();
            } catch (UnsatisfiedLinkError ignored) {
                // Older CLI binaries within the same 0.1.* series do not register app icon hooks.
            }
            if (wantsIcon) {
                final String iconPkg = manifest.packageName;
                final String iconAct = activityClassName;
                final String launcherComp = manifest.launcherComponentName;
                final boolean explicitEntry = entryActivity != null && !entryActivity.isEmpty();
                sMainHandler.post(() -> HostAppIcon.publish(
                        appContext, sharedPm, appInfo, iconPkg, iconAct,
                        launcherComp, explicitEntry));
            }

            // 12. Enter live Android main Looper (handles Activity transitions, Compose Recomposer, VSYNC, input, stop).
            Looper.loop();
        } catch (MainLoopExit exit) {
            // requestStop already tore down the process on its main thread.
        } catch (Throwable t) {
            TelemetryLog.failure(t);
            System.err.println("[Artlet][runApk] Uncaught Throwable: " + t);
            t.printStackTrace(System.err);
            String msg = t.getClass().getName() + ": " + (t.getMessage() != null ? t.getMessage() : "");
            if (t.getCause() != null) {
                msg += " (caused by " + t.getCause().getClass().getName() + ": "
                        + t.getCause().getMessage() + ")";
            }
            NativeBridge.nativeOnError(msg);
        } finally {
            sStopping.set(true);
            try {
                flushPendingScroll();
                HostVsyncScheduler.shutdown();
                HostServiceRegistry.setActivityManagerBridge(null);
                ArtletProcess proc = sProcess;
                sProcess = null;
                if (proc != null) {
                    proc.shutdown();
                }
                dev.artlet.services.HostWebViewSupport.shutdown();
                dev.artlet.webview.HostCookieManager.flushIfActive();
                ackAwaitingInputSeqs();
                HostShutdown.retireIdleWorkers(dataDirPath);
            } finally {
                try {
                    HostServiceRegistry.releaseClients();
                } finally {
                    // onDestroy and provider shutdown may have posted final applies.
                    dev.artlet.services.HostSharedPreferences.waitForPendingWrites();
                }
                TelemetryLog.finish(dataDirPath);
            }
            NativeBridge.nativeOnAppTeardownComplete(HostShutdown.describeRemainingNonDaemonThreads());
        }
    }

    private static HostViewRoot getActiveViewRoot() {
        ArtletProcess proc = sProcess;
        return proc != null ? proc.getActiveViewRoot() : null;
    }

    public static boolean dispatchTap(final int x, final int y, final long inputSeq) {
        return dispatchInputAndCommit(inputSeq, root -> root.dispatchTouch(x, y, inputSeq));
    }

    public static boolean dispatchTouchEvent(final int action,
                                             final int x,
                                             final int y,
                                             final long inputSeq) {
        return dispatchInputAndCommit(inputSeq, root -> {
            switch (action) {
                case TOUCH_DOWN:
                    root.dispatchTouchDown(x, y, inputSeq);
                    break;
                case TOUCH_MOVE:
                    root.dispatchTouchMove(x, y, inputSeq);
                    break;
                case TOUCH_UP:
                    root.dispatchTouchUp(x, y, inputSeq);
                    break;
                case TOUCH_CANCEL:
                default:
                    root.dispatchTouchCancel(inputSeq);
                    break;
            }
        });
    }

    // Run MOVE before traversal at the display rate. Chaining Handler delays
    // drifts by the cost of input dispatch and occasionally skips a whole frame.
    private static final class SwipeTimeline implements Choreographer.FrameCallback, Runnable {
        private final Handler handler;
        private final int durationMs;
        private final int steps;
        private long startNs;
        private long tickNs;
        private float position;
        private Runnable step;

        SwipeTimeline(Handler handler, int durationMs) {
            this.handler = handler;
            this.durationMs = durationMs;
            steps = Math.max(4, Math.min(60, durationMs / 16));
        }

        void start(Runnable step) {
            this.step = step;
            startNs = System.nanoTime();
            next();
        }

        void next() {
            if (HostVsyncScheduler.isControlledClock()) {
                // The controlled path advances by an explicit number of pumps.
                handler.postDelayed(step, Math.max(8L, durationMs / steps));
            } else if (HostVsyncScheduler.isPaused()) {
                handler.postDelayed(this, Math.max(8L, durationMs / steps));
            } else {
                Choreographer.getInstance().postFrameCallback(this);
                // The window can be minimized while waiting for a display pulse.
                handler.postDelayed(this, 100);
            }
        }

        @Override public void doFrame(long frameTimeNanos) {
            handler.removeCallbacks(this);
            tickNs = frameTimeNanos;
            step.run();
        }

        @Override public void run() {
            Choreographer.getInstance().removeFrameCallback(this);
            tickNs = System.nanoTime();
            step.run();
        }

        boolean hasMove() { return position < 1f; }

        float position(int index) {
            float t = HostVsyncScheduler.isControlledClock() ? (float) index / steps
                    : (float) (tickNs - startNs) / TimeUnit.MILLISECONDS.toNanos(durationMs);
            position = Math.max(position, Math.min(1f, t));
            return position;
        }
    }

    public static boolean dispatchSwipe(final int x1,
                                        final int y1,
                                        final int x2,
                                        final int y2,
                                        final int durationMs,
                                        final long inputSeq) {
        final Handler handler = sMainHandler;
        if (handler == null || sStopping.get()) {
            return false;
        }
        final int clampedDur = Math.max(32, Math.min(5000, durationMs > 0 ? durationMs : 300));
        final SwipeTimeline timeline = new SwipeTimeline(handler, clampedDur);

        final GestureLatch latch = new GestureLatch(inputSeq);
        final boolean[] ok = new boolean[]{false};
        final long errSeqBefore = sRuntimeErrorSeq.get();

        final Runnable[] stepRunner = new Runnable[1];
        final int[] idx = new int[]{0};
        final long[] gestureToken = new long[]{0L};
        final long[] startGen = new long[]{0L};

        stepRunner[0] = () -> {
            try {
                if (sStopping.get()) {
                    latch.countDown();
                    return;
                }
                HostViewRoot root = getActiveViewRoot();
                int cur = idx[0];
                if (cur == 0) {
                    if (root == null) {
                        latch.countDown();
                        return;
                    }
                    gestureToken[0] = sActiveGestureToken.incrementAndGet();
                    startGen[0] = root.getRootGeneration();
                    // Hold back inputSeq acknowledgement until ACTION_UP or root-change cancellation
                    // so intermediate move traversals or mid-gesture Activity launches cannot
                    // satisfy wait_idle(after_input=inputSeq) prematurely.
                    root.dispatchTouchDown(x1, y1, root.getLastCommittedInputSeq());
                    if (HostVsyncScheduler.isControlledClock()) {
                        HostVsyncScheduler.pumpPendingVsync();
                    } else {
                        root.scheduleTraversals();
                    }
                    idx[0] = 1;
                    timeline.start(stepRunner[0]);
                    return;
                }
                if (sActiveGestureToken.get() != gestureToken[0]) {
                    latch.countDown();
                    return;
                }
                if (root == null || root.getRootGeneration() != startGen[0]) {
                    // Foreground root changed mid-gesture (old root already received ACTION_CANCEL
                    // in setActive(false)); do not inject orphan MOVE/UP into the new Activity.
                    latch.delivered();
                    finishGestureAndCommit(handler, inputSeq, errSeqBefore, ok, latch, 2);
                    return;
                }
                if (timeline.hasMove()) {
                    float t = timeline.position(cur);
                    int xi = Math.round(x1 + (x2 - x1) * t);
                    int yi = Math.round(y1 + (y2 - y1) * t);
                    root.dispatchTouchMove(xi, yi, root.getLastCommittedInputSeq());
                    if (HostVsyncScheduler.isControlledClock()) {
                        HostVsyncScheduler.pumpPendingVsync();
                    } else {
                        root.scheduleTraversals();
                    }
                    idx[0] = cur + 1;
                    timeline.next();
                } else {
                    root.dispatchTouchUp(x2, y2, inputSeq);
                    latch.delivered();
                    finishSwipe(handler, root, inputSeq, errSeqBefore, ok, latch);
                }
            } catch (Throwable t) {
                reportUncaughtError("dispatchSwipe", t);
                latch.countDown();
            }
        };

        handler.post(stepRunner[0]);
        return latch.awaitCommit(clampedDur) && ok[0];
    }

    /**
     * Drives a genuine Android long-press: ACTION_DOWN, hold for durationMs on the main Looper
     * so ViewConfiguration.getLongPressTimeout() and Compose combinedClickable fire natively,
     * followed by ACTION_UP and atomic frame commit.
     */
    public static boolean dispatchLongPress(final int x,
                                            final int y,
                                            final int durationMs,
                                            final long inputSeq) {
        final Handler handler = sMainHandler;
        if (handler == null || sStopping.get()) {
            return false;
        }
        final int clampedDur = Math.max(450, Math.min(5000, durationMs > 0 ? durationMs : 650));
        final GestureLatch latch = new GestureLatch(inputSeq);
        final boolean[] ok = new boolean[]{false};
        final long errSeqBefore = sRuntimeErrorSeq.get();

        handler.post(() -> {
            try {
                HostViewRoot root = getActiveViewRoot();
                if (root == null || sStopping.get()) {
                    latch.countDown();
                    return;
                }
                final long gestureToken = sActiveGestureToken.incrementAndGet();
                final long startGen = root.getRootGeneration();
                root.dispatchTouchDown(x, y, root.getLastCommittedInputSeq());
                HostVsyncScheduler.pumpPendingVsync();
                handler.postDelayed(() -> {
                    try {
                        if (sStopping.get() || sActiveGestureToken.get() != gestureToken) {
                            latch.countDown();
                            return;
                        }
                        HostViewRoot r = getActiveViewRoot();
                        HostVsyncScheduler.pumpPendingVsync();
                        if (r != null && r.getRootGeneration() == startGen) {
                            r.dispatchTouchUp(x, y, inputSeq);
                        }
                        latch.delivered();
                        finishGestureAndCommit(handler, inputSeq, errSeqBefore, ok, latch, 3);
                    } catch (Throwable t) {
                        reportUncaughtError("dispatchLongPress-up", t);
                        latch.countDown();
                    }
                }, clampedDur);
            } catch (Throwable t) {
                reportUncaughtError("dispatchLongPress", t);
                latch.countDown();
            }
        });

        return latch.awaitCommit(clampedDur) && ok[0];
    }

    // A ctl input is acknowledged only after the foreground frame has really committed.
    // A cold GPU pipeline can spend seconds compiling shaders inside syncAndDraw. Keep
    // the normal UI budget for dispatch, callbacks and layout, and credit only measured
    // HWUI time after delivery. A stuck RenderThread must still hit a finite deadline.
    private static final class GestureLatch extends CountDownLatch {
        private static final long UI_TIMEOUT_NS = TimeUnit.SECONDS.toNanos(5);
        private static final long MAX_SYNC_NS = TimeUnit.SECONDS.toNanos(5);
        private final long inputSeq;
        private volatile long syncAtDeliveryNs = -1;

        GestureLatch(long inputSeq) {
            super(1);
            this.inputSeq = inputSeq;
        }

        void delivered() {
            recordCompletedInputSeq(inputSeq);
            syncAtDeliveryNs = HostHardwareRenderer.getSyncTimeNanos();
        }

        boolean awaitCommit(int gestureMs) {
            long budget = UI_TIMEOUT_NS + TimeUnit.MILLISECONDS.toNanos(gestureMs);
            long deadline = System.nanoTime() + budget;
            long remaining = budget;
            try {
                while (!await(remaining, TimeUnit.NANOSECONDS)) {
                    if (sStopping.get()) return false;
                    long baseline = syncAtDeliveryNs;
                    long sync = baseline < 0 ? 0 : HostHardwareRenderer.getSyncTimeNanos() - baseline;
                    remaining = deadline + Math.min(sync, MAX_SYNC_NS) - System.nanoTime();
                    if (remaining <= 0) {
                        System.err.println("[Artlet][Input] timeout inputSeq=" + inputSeq
                                + " phase=" + (baseline < 0 ? "dispatch" : "commit")
                                + " hwuiSyncMs=" + TimeUnit.NANOSECONDS.toMillis(sync));
                        return false;
                    }
                }
                return true;
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                return false;
            }
        }
    }

    private static void finishSwipe(Handler handler, HostViewRoot root, long inputSeq,
                                    long errSeqBefore, boolean[] ok, GestureLatch latch) {
        if (HostVsyncScheduler.isControlledClock() || HostVsyncScheduler.isPaused()) {
            finishGestureAndCommit(handler, inputSeq, errSeqBefore, ok, latch, 3);
            return;
        }
        // ACTION_UP runs before traversal. Check that frame after Choreographer
        // returns. Pumping additional frames here queues the fling all at once.
        root.scheduleTraversals();
        handler.post(() -> {
            if (root == getActiveViewRoot() && root.isActive()
                    && root.getLastCommittedRootGeneration() == root.getRootGeneration()
                    && root.getLastCommittedInputSeq() >= inputSeq
                    && !isAwaitingCommitSeq(inputSeq)) {
                ok[0] = sRuntimeErrorSeq.get() == errSeqBefore;
                latch.countDown();
            } else {
                finishGestureAndCommit(handler, inputSeq, errSeqBefore, ok, latch, 0);
            }
        });
    }

    private static void finishGestureAndCommit(final Handler handler,
                                               final long inputSeq,
                                               final long errSeqBefore,
                                               final boolean[] ok,
                                               final CountDownLatch latch,
                                               final int remainingPumps) {
        handler.post(() -> {
            try {
                if (sRuntimeErrorSeq.get() != errSeqBefore) {
                    // An app/lifecycle exception was already recorded during this gesture;
                    // do not run a secondary commit that would mask last_error_ or double-count it.
                    ok[0] = false;
                    latch.countDown();
                    return;
                }
                if (remainingPumps > 0) {
                    HostVsyncScheduler.pumpPendingVsync();
                    finishGestureAndCommit(handler, inputSeq, errSeqBefore, ok, latch, remainingPumps - 1);
                } else {
                    HostViewRoot r = getActiveViewRoot();
                    if (r == null) {
                        ArtletProcess proc = sProcess;
                        if (proc != null && proc.activityManager.getStackSize() == 0) {
                            // Input legitimately finished the last Activity in the Task.
                            ackAwaitingInputSeqs();
                            ok[0] = (sRuntimeErrorSeq.get() == errSeqBefore);
                        } else if (sRuntimeErrorSeq.get() == errSeqBefore) {
                            reportUncaughtError("gesture-commit",
                                    new IllegalStateException("No active HostViewRoot for inputSeq=" + inputSeq));
                            ok[0] = false;
                        }
                        latch.countDown();
                        return;
                    }
                    // Narrowly scoped duplicate-commit suppression: only skip the final forced
                    // traversal when a prior VSync/traversal already committed this exact root
                    // generation and inputSeq with zero pending UI, child-surface, or in-flight
                    // Choreographer work. Never applied to wait-idle forceCommitFrame().
                    boolean canReuse =
                            (sRuntimeErrorSeq.get() == errSeqBefore)
                            && r.isActive()
                            && r.getRootGeneration() != 0L
                            && r.getLastCommittedRootGeneration() == r.getRootGeneration()
                            && r.getLastCommittedInputSeq() >= inputSeq
                            && !isAwaitingCommitSeq(inputSeq)
                            && !r.hasPendingTraversal()
                            && !r.hasChildSurfaceDirtyPending()
                            && !HostVsyncScheduler.hasPendingVsync()
                            && !HostVsyncScheduler.hasInFlightChoreographerFrame();
                    if (canReuse) {
                        ok[0] = true;
                        latch.countDown();
                        return;
                    }
                    HostViewRoot.TraversalOutcome outcome = r.performTraversalsNow(
                            inputSeq, true, NativeBridge.FRAME_CAUSE_CTL_FORCED_COMMIT);
                    if ((outcome == HostViewRoot.TraversalOutcome.FAILED
                            || outcome == HostViewRoot.TraversalOutcome.INACTIVE)
                            && sRuntimeErrorSeq.get() == errSeqBefore) {
                        reportUncaughtError("gesture-commit",
                                new IllegalStateException(
                                        "Frame commit failed for inputSeq=" + inputSeq + " (" + outcome + ")"));
                    }
                    ok[0] = (outcome != HostViewRoot.TraversalOutcome.FAILED
                            && outcome != HostViewRoot.TraversalOutcome.INACTIVE)
                            && (sRuntimeErrorSeq.get() == errSeqBefore);
                    latch.countDown();
                }
            } catch (Throwable t) {
                reportUncaughtError("gesture-commit", t);
                latch.countDown();
            }
        });
    }

    public static boolean dispatchKey(final int keyCode, final long inputSeq) {
        return dispatchInputAndCommit(inputSeq, root -> root.dispatchKey(keyCode, inputSeq));
    }

    public static boolean dispatchText(final String text, final long inputSeq) {
        return dispatchInputAndCommit(inputSeq, root -> root.dispatchText(text, inputSeq));
    }

    public static String dispatchClearText(final long inputSeq) {
        Handler handler = sMainHandler;
        if (handler == null || sStopping.get()) {
            return "not_running";
        }
        final GestureLatch latch = new GestureLatch(inputSeq);
        final boolean[] ok = new boolean[]{false};
        final String[] result = new String[]{"timeout"};
        final long errSeqBefore = sRuntimeErrorSeq.get();
        handler.post(() -> {
            try {
                flushPendingScroll();
                HostViewRoot root = getActiveViewRoot();
                if (root == null) {
                    result[0] = "no_active_window";
                    recordCompletedInputSeq(inputSeq);
                    ackAwaitingInputSeqs();
                    latch.countDown();
                    return;
                }
                if (!root.dispatchClearText(inputSeq)) {
                    result[0] = "clear_failed_or_unsupported";
                    recordCompletedInputSeq(inputSeq);
                    ackAwaitingInputSeqs();
                    latch.countDown();
                    return;
                }
                result[0] = "ok";
                latch.delivered();
                finishGestureAndCommit(handler, inputSeq, errSeqBefore, ok, latch, 3);
                return;
            } catch (Throwable t) {
                result[0] = "exception: " + t;
                reportUncaughtError("dispatchClearText", t);
            }
            latch.countDown();
        });
        if (!latch.awaitCommit(0)) {
            return "timeout";
        }
        if (!"ok".equals(result[0])) {
            return result[0];
        }
        return ok[0] ? "ok" : "commit_failed";
    }

    public static String dispatchImeAction(final int actionId, final long inputSeq) {
        Handler handler = sMainHandler;
        if (handler == null || sStopping.get()) {
            return "not_running";
        }
        final GestureLatch latch = new GestureLatch(inputSeq);
        final boolean[] ok = new boolean[]{false};
        final String[] result = new String[]{"timeout"};
        final long errSeqBefore = sRuntimeErrorSeq.get();
        handler.post(() -> {
            try {
                flushPendingScroll();
                HostViewRoot root = getActiveViewRoot();
                if (root == null) {
                    result[0] = "no_active_window";
                    recordCompletedInputSeq(inputSeq);
                    ackAwaitingInputSeqs();
                    latch.countDown();
                    return;
                }
                if (!root.dispatchImeAction(actionId, inputSeq)) {
                    result[0] = "no_focused_editor_or_unsupported";
                    recordCompletedInputSeq(inputSeq);
                    ackAwaitingInputSeqs();
                    latch.countDown();
                    return;
                }
                result[0] = "ok";
                latch.delivered();
                finishGestureAndCommit(handler, inputSeq, errSeqBefore, ok, latch, 3);
                return;
            } catch (Throwable t) {
                result[0] = "exception: " + t;
                reportUncaughtError("dispatchImeAction", t);
            }
            latch.countDown();
        });
        if (!latch.awaitCommit(0)) {
            return "timeout";
        }
        if (!"ok".equals(result[0])) {
            return result[0];
        }
        return ok[0] ? "ok" : "commit_failed";
    }

    /**
     * Interactive desktop (SDL3) input dispatch: delivers input on the Android main Looper and
     * schedules a real Choreographer/VSync traversal instead of synchronously pumping synthetic
     * VSync ticks, preserving full input_seq accounting for wait-idle even on no-op events.
     */
    public static boolean dispatchInteractiveTouchEvent(final int action,
                                                        final int x,
                                                        final int y,
                                                        final long inputSeq) {
        if (HostVsyncScheduler.isControlledClock()) {
            return dispatchTouchEvent(action, x, y, inputSeq);
        }
        return dispatchInteractiveInput(inputSeq, root -> {
            switch (action) {
                case TOUCH_DOWN:
                    root.dispatchTouchDown(x, y, inputSeq);
                    break;
                case TOUCH_MOVE:
                    root.dispatchTouchMove(x, y, inputSeq);
                    break;
                case TOUCH_UP:
                    root.dispatchTouchUp(x, y, inputSeq);
                    break;
                case TOUCH_CANCEL:
                default:
                    root.dispatchTouchCancel(inputSeq);
                    break;
            }
        });
    }

    public static boolean dispatchInteractiveKey(final int keyCode, final long inputSeq) {
        if (HostVsyncScheduler.isControlledClock()) {
            return dispatchKey(keyCode, inputSeq);
        }
        return dispatchInteractiveInput(inputSeq, root -> root.dispatchKey(keyCode, inputSeq));
    }

    public static boolean dispatchInteractiveText(final String text, final long inputSeq) {
        if (HostVsyncScheduler.isControlledClock()) {
            return dispatchText(text, inputSeq);
        }
        return dispatchInteractiveInput(inputSeq, root -> root.dispatchText(text, inputSeq));
    }

    public static boolean dispatchInteractiveSwipe(final int x1,
                                                   final int y1,
                                                   final int x2,
                                                   final int y2,
                                                   final int durationMs,
                                                   final long inputSeq) {
        if (HostVsyncScheduler.isControlledClock()) {
            return dispatchSwipe(x1, y1, x2, y2, durationMs, inputSeq);
        }
        final Handler handler = sMainHandler;
        if (handler == null || sStopping.get()) {
            return false;
        }
        final int clampedDur = Math.max(32, Math.min(5000, durationMs > 0 ? durationMs : 160));
        final SwipeTimeline timeline = new SwipeTimeline(handler, clampedDur);

        final CountDownLatch latch = new CountDownLatch(1);
        final boolean[] ok = new boolean[]{false};
        final long errSeqBefore = sRuntimeErrorSeq.get();

        final Runnable[] stepRunner = new Runnable[1];
        final int[] idx = new int[]{0};
        final long[] gestureToken = new long[]{0L};
        final long[] startGen = new long[]{0L};

        stepRunner[0] = () -> {
            try {
                if (sStopping.get()) {
                    latch.countDown();
                    return;
                }
                if (idx[0] == 0) flushPendingScroll();
                HostViewRoot root = getActiveViewRoot();
                int cur = idx[0];
                if (cur == 0) {
                    if (root == null) {
                        recordCompletedInputSeq(inputSeq);
                        ackAwaitingInputSeqs();
                        ok[0] = (sRuntimeErrorSeq.get() == errSeqBefore);
                        latch.countDown();
                        return;
                    }
                    gestureToken[0] = sActiveGestureToken.incrementAndGet();
                    startGen[0] = root.getRootGeneration();
                    root.dispatchTouchDown(x1, y1, root.getLastCommittedInputSeq());
                    root.scheduleTraversals();
                    idx[0] = 1;
                    timeline.start(stepRunner[0]);
                    return;
                }
                if (sActiveGestureToken.get() != gestureToken[0]) {
                    recordCompletedInputSeq(inputSeq);
                    ackAwaitingInputSeqs();
                    ok[0] = (sRuntimeErrorSeq.get() == errSeqBefore);
                    latch.countDown();
                    return;
                }
                if (root == null || root.getRootGeneration() != startGen[0]) {
                    recordCompletedInputSeq(inputSeq);
                    scheduleOrAckInteractiveInput(root, inputSeq);
                    ok[0] = (sRuntimeErrorSeq.get() == errSeqBefore);
                    latch.countDown();
                    return;
                }
                if (timeline.hasMove()) {
                    float t = timeline.position(cur);
                    int xi = Math.round(x1 + (x2 - x1) * t);
                    int yi = Math.round(y1 + (y2 - y1) * t);
                    root.dispatchTouchMove(xi, yi, root.getLastCommittedInputSeq());
                    root.scheduleTraversals();
                    idx[0] = cur + 1;
                    timeline.next();
                } else {
                    root.dispatchTouchUp(x2, y2, inputSeq);
                    recordCompletedInputSeq(inputSeq);
                    scheduleOrAckInteractiveInput(getActiveViewRoot(), inputSeq);
                    ok[0] = (sRuntimeErrorSeq.get() == errSeqBefore);
                    latch.countDown();
                }
            } catch (Throwable t) {
                reportUncaughtError("dispatchInteractiveSwipe", t);
                latch.countDown();
            }
        };

        handler.post(stepRunner[0]);
        try {
            return latch.await(Math.max(5000L, clampedDur + 5000L), TimeUnit.MILLISECONDS) && ok[0];
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return false;
        }
    }

    /**
     * Interactive desktop mouse hover (ENTER/MOVE/EXIT). Intentionally does not allocate or
     * advance inputSeq so background cursor motion never pollutes Agent/CI input ordering or
     * forces redundant redraws when no View/Compose/Flutter widget reacts to hover.
     */
    public static boolean dispatchInteractiveHover(final int action,
                                                   final int x,
                                                   final int y,
                                                   final int buttonState,
                                                   final int metaState) {
        final Handler handler = sMainHandler;
        if (handler == null || sStopping.get()) {
            return false;
        }
        final CountDownLatch latch = new CountDownLatch(1);
        final boolean[] ok = new boolean[]{false};
        final long errSeqBefore = sRuntimeErrorSeq.get();
        handler.post(() -> {
            try {
                HostViewRoot root = getActiveViewRoot();
                if (root != null) {
                    root.dispatchHoverEvent(action, x, y, buttonState, metaState);
                    if (root.hasPendingTraversal()
                            || root.hasChildSurfaceDirtyPending()
                            || HostVsyncScheduler.hasPendingVsync()
                            || HostVsyncScheduler.hasInFlightChoreographerFrame()) {
                        root.scheduleTraversals();
                    }
                }
                ok[0] = (sRuntimeErrorSeq.get() == errSeqBefore);
            } catch (Throwable t) {
                reportUncaughtError("dispatchInteractiveHover", t);
            } finally {
                latch.countDown();
            }
        });
        try {
            return latch.await(2, TimeUnit.SECONDS) && ok[0];
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return false;
        }
    }

    // Main-Looper only. Keep the samples for one frame together, including their exact
    // sequence numbers: other input producers can allocate sequences between wheel events.
    private static PendingScroll sPendingScroll;

    private static final class PendingScroll implements Choreographer.FrameCallback {
        final HostViewRoot root;
        final long generation;
        final int x, y, meta;
        final ArrayList<Long> sequences = new ArrayList<>();
        float dx, dy;

        PendingScroll(HostViewRoot root, int x, int y, int meta) {
            this.root = root;
            this.generation = root.getRootGeneration();
            this.x = x;
            this.y = y;
            this.meta = meta;
        }

        boolean matches(HostViewRoot target, int px, int py, int modifiers) {
            return root == target && generation == root.getRootGeneration()
                    && x == px && y == py && meta == modifiers;
        }

        @Override public void doFrame(long frameTimeNanos) {
            if (sPendingScroll == this) deliver();
        }

        void deliver() {
            sPendingScroll = null;
            long last = sequences.get(sequences.size() - 1);
            try {
                if (!sStopping.get() && root == getActiveViewRoot() && root.isActive()
                        && generation == root.getRootGeneration() && !HostVsyncScheduler.isPaused()) {
                    root.dispatchScrollPixels(x, y, dx, dy, meta, last);
                }
            } catch (Throwable t) {
                reportUncaughtError("dispatchInteractiveScroll", t);
            } finally {
                for (long seq : sequences) recordCompletedInputSeq(seq);
                if (sStopping.get() || HostVsyncScheduler.isPaused()) ackAwaitingInputSeqs();
                else scheduleOrAckInteractiveInput(getActiveViewRoot(), last);
            }
        }
    }

    private static void flushPendingScroll() {
        PendingScroll pending = sPendingScroll;
        if (pending == null) return;
        Choreographer.getInstance().removeFrameCallback(pending);
        pending.deliver();
    }

    public static boolean dispatchInteractiveScroll(int x, int y, float dx, float dy,
                                                     int metaState, long inputSeq) {
        if (HostVsyncScheduler.isControlledClock()) {
            return dispatchInputAndCommit(inputSeq,
                    root -> root.dispatchScrollPixels(x, y, dx, dy, metaState, inputSeq));
        }
        Handler handler = sMainHandler;
        if (handler == null || sStopping.get()) return false;
        return handler.post(() -> {
            if (sPendingScroll != null && !sPendingScroll.matches(getActiveViewRoot(), x, y, metaState)) {
                flushPendingScroll();
            }
            HostViewRoot root = getActiveViewRoot();
            if (root == null || !root.isActive() || sStopping.get() || HostVsyncScheduler.isPaused()) {
                recordCompletedInputSeq(inputSeq);
                ackAwaitingInputSeqs();
                return;
            }
            if (sPendingScroll == null) {
                sPendingScroll = new PendingScroll(root, x, y, metaState);
                Choreographer.getInstance().postFrameCallback(sPendingScroll);
            }
            sPendingScroll.dx += dx;
            sPendingScroll.dy += dy;
            sPendingScroll.sequences.add(inputSeq);
        });
    }

    public static boolean dispatchInteractiveMouseButton(final int action,
                                                         final int androidButton,
                                                         final int x,
                                                         final int y,
                                                         final int buttonState,
                                                         final int metaState,
                                                         final long inputSeq) {
        if (HostVsyncScheduler.isControlledClock()) {
            return dispatchInputAndCommit(inputSeq, root ->
                    root.dispatchMouseButton(action, androidButton, x, y, buttonState, metaState, inputSeq));
        }
        return dispatchInteractiveInput(inputSeq, root ->
                root.dispatchMouseButton(action, androidButton, x, y, buttonState, metaState, inputSeq));
    }

    public static boolean dispatchInteractiveMultiTouch(final int action,
                                                        final int x0,
                                                        final int y0,
                                                        final int x1,
                                                        final int y1,
                                                        final int metaState,
                                                        final long inputSeq) {
        if (HostVsyncScheduler.isControlledClock()) {
            return dispatchInputAndCommit(inputSeq, root ->
                    root.dispatchMultiTouchEvent(action, x0, y0, x1, y1, metaState, inputSeq));
        }
        return dispatchInteractiveInput(inputSeq, root ->
                root.dispatchMultiTouchEvent(action, x0, y0, x1, y1, metaState, inputSeq));
    }

    /**
     * Drives a smooth 2-finger symmetric pinch gesture centered at (cx, cy) (for Ctrl+Wheel zoom).
     * Positive scaleDelta expands fingers outward (zoom in); negative contracts inward (zoom out).
     */
    public static boolean dispatchInteractivePinch(final int cx,
                                                   final int cy,
                                                   final float scaleDelta,
                                                   final int metaState,
                                                   final long inputSeq) {
        final Handler handler = sMainHandler;
        if (handler == null || sStopping.get()) {
            return false;
        }
        final int steps = 5;
        final long stepDelayMs = 16L;
        final float clampedDelta = Math.max(-1.0f, Math.min(1.0f, scaleDelta));

        final CountDownLatch latch = new CountDownLatch(1);
        final boolean[] ok = new boolean[]{false};
        final long errSeqBefore = sRuntimeErrorSeq.get();
        final Runnable[] stepRunner = new Runnable[1];
        final int[] idx = new int[]{0};
        final long[] gestureToken = new long[]{0L};
        final long[] startGen = new long[]{0L};
        final int[] dims = new int[]{DeviceState.DEFAULT_WIDTH_PX, DeviceState.DEFAULT_HEIGHT_PX};
        final float[] geom = new float[]{190.0f, 280.0f, (float) cx, (float) cy};

        stepRunner[0] = () -> {
            try {
                if (sStopping.get()) {
                    latch.countDown();
                    return;
                }
                if (idx[0] == 0) flushPendingScroll();
                HostViewRoot root = getActiveViewRoot();
                int cur = idx[0];
                if (cur == 0) {
                    if (root == null || !root.isActive()) {
                        recordCompletedInputSeq(inputSeq);
                        ackAwaitingInputSeqs();
                        ok[0] = (sRuntimeErrorSeq.get() == errSeqBefore);
                        latch.countDown();
                        return;
                    }
                    ArtletProcess proc = sProcess;
                    float density = 2.0f;
                    if (proc != null) {
                        dims[0] = Math.max(1, proc.deviceState.widthPx);
                        dims[1] = Math.max(1, proc.deviceState.heightPx);
                        density = Math.max(1.0f, proc.deviceState.densityDpi / 160.0f);
                    }
                    // Keep initial 2-finger span above AOSP ScaleGestureDetector config_minScalingSpan
                    // (~27mm ~= 170dp -> half >= 95dp) so Ctrl+Wheel triggers real pinch scaling.
                    float maxHalf = Math.max(40.0f, (dims[0] - 24.0f) * 0.5f);
                    float minHalf = Math.min(maxHalf * 0.65f, Math.max(96.0f * density, 190.0f));
                    float zoomOutStart = Math.min(maxHalf, minHalf * 1.45f);
                    float sHalf = (clampedDelta >= 0.0f) ? minHalf : zoomOutStart;
                    float eHalf = Math.max(minHalf * 0.72f,
                            Math.min(maxHalf, sHalf * (1.0f + 0.45f * clampedDelta)));
                    float maxSpanHalf = Math.max(sHalf, eHalf);
                    float anchorX = Math.max(maxSpanHalf + 8.0f,
                            Math.min(dims[0] - 8.0f - maxSpanHalf, (float) cx));
                    float anchorY = Math.max(8.0f, Math.min(dims[1] - 8.0f, (float) cy));
                    geom[0] = sHalf;
                    geom[1] = eHalf;
                    geom[2] = anchorX;
                    geom[3] = anchorY;

                    gestureToken[0] = sActiveGestureToken.incrementAndGet();
                    startGen[0] = root.getRootGeneration();
                    int x0 = Math.max(0, Math.min(dims[0] - 1, Math.round(anchorX - sHalf)));
                    int x1 = Math.max(0, Math.min(dims[0] - 1, Math.round(anchorX + sHalf)));
                    int y0 = Math.max(0, Math.min(dims[1] - 1, Math.round(anchorY)));
                    root.dispatchMultiTouchEvent(0, x0, y0, x1, y0, metaState, root.getLastCommittedInputSeq());
                    if (HostVsyncScheduler.isControlledClock()) {
                        HostVsyncScheduler.pumpPendingVsync();
                    } else {
                        root.scheduleTraversals();
                    }
                    idx[0] = 1;
                    handler.postDelayed(stepRunner[0], stepDelayMs);
                    return;
                }
                if (sActiveGestureToken.get() != gestureToken[0]
                        || root == null || root.getRootGeneration() != startGen[0]) {
                    recordCompletedInputSeq(inputSeq);
                    scheduleOrAckInteractiveInput(root, inputSeq);
                    ok[0] = (sRuntimeErrorSeq.get() == errSeqBefore);
                    latch.countDown();
                    return;
                }
                float t = Math.min(1.0f, (float) cur / (float) steps);
                float half = geom[0] + (geom[1] - geom[0]) * t;
                int x0 = Math.max(0, Math.min(dims[0] - 1, Math.round(geom[2] - half)));
                int x1 = Math.max(0, Math.min(dims[0] - 1, Math.round(geom[2] + half)));
                int y0 = Math.max(0, Math.min(dims[1] - 1, Math.round(geom[3])));
                if (cur <= steps) {
                    root.dispatchMultiTouchEvent(1, x0, y0, x1, y0, metaState, root.getLastCommittedInputSeq());
                    if (HostVsyncScheduler.isControlledClock()) {
                        HostVsyncScheduler.pumpPendingVsync();
                    } else {
                        root.scheduleTraversals();
                    }
                    idx[0] = cur + 1;
                    handler.postDelayed(stepRunner[0], stepDelayMs);
                } else {
                    root.dispatchMultiTouchEvent(2, x0, y0, x1, y0, metaState, inputSeq);
                    recordCompletedInputSeq(inputSeq);
                    if (HostVsyncScheduler.isControlledClock()) {
                        finishGestureAndCommit(handler, inputSeq, errSeqBefore, ok, latch, 2);
                        return;
                    }
                    scheduleOrAckInteractiveInput(getActiveViewRoot(), inputSeq);
                    ok[0] = (sRuntimeErrorSeq.get() == errSeqBefore);
                    latch.countDown();
                }
            } catch (Throwable t) {
                reportUncaughtError("dispatchInteractivePinch", t);
                latch.countDown();
            }
        };

        handler.post(stepRunner[0]);
        try {
            return latch.await(5, TimeUnit.SECONDS) && ok[0];
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return false;
        }
    }

    public static boolean dispatchInteractiveKeyEvent(final int action,
                                                      final int keyCode,
                                                      final int metaState,
                                                      final int repeatCount,
                                                      final long inputSeq) {
        if (HostVsyncScheduler.isControlledClock()) {
            return dispatchInputAndCommit(inputSeq, root ->
                    root.dispatchKeyEvent(action, keyCode, metaState, repeatCount, false, inputSeq));
        }
        return dispatchInteractiveInput(inputSeq, root ->
                root.dispatchKeyEvent(action, keyCode, metaState, repeatCount, false, inputSeq));
    }

    public static boolean dispatchInteractiveTextComposition(final String text,
                                                             final int cursorStart,
                                                             final int selectionLen,
                                                             final long inputSeq) {
        if (HostVsyncScheduler.isControlledClock()) {
            return dispatchInputAndCommit(inputSeq, root ->
                    root.dispatchTextComposition(text, cursorStart, selectionLen, inputSeq));
        }
        return dispatchInteractiveInput(inputSeq, root ->
                root.dispatchTextComposition(text, cursorStart, selectionLen, inputSeq));
    }

    public static void onHostClipboardChanged(final String text) {
        Handler handler = sMainHandler;
        if (handler == null || sStopping.get()) {
            HostServiceRegistry.onHostClipboardChanged(text);
            return;
        }
        handler.post(() -> HostServiceRegistry.onHostClipboardChanged(text));
    }

    public static void setDisplayPaused(final boolean paused) {
        HostVsyncScheduler.setPaused(paused);
        Handler handler = sMainHandler;
        if (paused && handler != null) handler.post(ArtletBootstrap::flushPendingScroll);
    }

    public static void dispatchTrimMemory(final int level) {
        final ArtletProcess proc = sProcess;
        final Handler handler = sMainHandler;
        if (proc == null || proc.activityManager == null || handler == null || sStopping.get()) {
            return;
        }
        handler.post(() -> {
            if (sStopping.get()) {
                return;
            }
            // The watchdog measures the whole process, including GPU allocations.
            // Let ART schedule managed heap collection off this notification path.
            proc.activityManager.dispatchTrimMemory(level);
        });
    }

    public static String configureNetwork(final int onlineMode, final int latencyMs) {
        return HostNetworkController.configure(onlineMode, latencyMs);
    }

    public static String reloadDeviceConfig() {
        return dev.artlet.services.VirtualDeviceConfig.reload();
    }

    /**
     * Launches an in-process Activity or Deep Link Intent on behalf of `adb shell am start`.
     */
    public static String startActivityFromShell(final String action,
                                                final String dataUri,
                                                final String component) {
        final ArtletProcess proc = sProcess;
        final Handler handler = sMainHandler;
        if (proc == null || proc.activityManager == null || handler == null || sStopping.get()) {
            return "ERR:application process is not ready";
        }
        final Intent intent = new Intent();
        if (action != null && !action.isEmpty()) {
            intent.setAction(action);
        }
        if (dataUri != null && !dataUri.isEmpty()) {
            if (intent.getAction() == null) {
                intent.setAction(Intent.ACTION_VIEW);
            }
            intent.setData(android.net.Uri.parse(dataUri));
        }
        if (component != null && !component.isEmpty()) {
            String pkg = proc.deviceState.packageName != null ? proc.deviceState.packageName : "";
            ComponentName cn = ComponentName.unflattenFromString(component);
            if (cn == null && component.startsWith(".") && !pkg.isEmpty()) {
                cn = new ComponentName(pkg, pkg + component);
            } else if (cn == null && !pkg.isEmpty()) {
                cn = new ComponentName(pkg, component);
            }
            if (cn != null) {
                intent.setComponent(cn);
            }
        }
        final int rc = proc.activityManager.startActivity(null, null, intent, -1);
        if (rc != 0) {
            return "ERR:unable to resolve target Activity (code=" + rc + ")";
        }
        final CountDownLatch latch = new CountDownLatch(1);
        handler.post(() -> {
            try {
                HostVsyncScheduler.pumpPendingVsync();
            } catch (Throwable ignored) {
            } finally {
                latch.countDown();
            }
        });
        try {
            latch.await(3, TimeUnit.SECONDS);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
        final dev.artlet.app.ActivityRecord top = proc.activityManager.getTopRecord();
        return "OK:" + (top != null && top.className != null ? top.className : "");
    }

    /**
     * Propagates live host display refresh-rate updates (e.g. from SDL3 window display queries)
     * into Android's IDisplayManager / DisplayManagerGlobal so Display.getRefreshRate() stays live.
     */
    public static void onHostDisplayRefreshRateChanged(final float refreshHz) {
        Handler handler = sMainHandler;
        if (handler == null || sStopping.get()) {
            HostServiceRegistry.updateDisplayRefreshRate(refreshHz);
            return;
        }
        handler.post(() -> HostServiceRegistry.updateDisplayRefreshRate(refreshHz));
    }

    /**
     * Advances the virtual controlled clock by deltaMs and deterministically pumps one 60Hz VSYNC
     * tick per 16ms slice so Choreographer & Compose animations progress reproducibly.
     */
    public static boolean advanceClockMs(final long deltaMs) {
        Handler handler = sMainHandler;
        if (handler == null || sStopping.get() || deltaMs < 0L) {
            return false;
        }
        int ticks = (int) Math.max(1L, Math.min(240L, (deltaMs + 15L) / 16L));
        long stepNs = (deltaMs * 1_000_000L) / ticks;
        for (int i = 0; i < ticks; i++) {
            HostVsyncScheduler.advanceControlledClockNs(stepNs);
            if (!pumpOneVsyncCycle(2000)) {
                return false;
            }
        }
        return forceCommitFrame(2000);
    }

    /** Capture semantics in the same traversal that commits the requested pixels. */
    public static boolean captureSnapshot(boolean unmerged) {
        return captureSnapshot(unmerged, 5000);
    }

    public static boolean captureSnapshot(boolean unmerged, int timeoutMs) {
        Handler handler = sMainHandler;
        if (handler == null || sStopping.get()) return false;
        final long waitMs = Math.max(10L, Math.min(30000L, timeoutMs > 0 ? (long) timeoutMs : 5000L));
        CountDownLatch latch = new CountDownLatch(1);
        boolean[] committed = new boolean[1];
        if (!handler.post(() -> {
            try {
                HostViewRoot root = getActiveViewRoot();
                if (root != null && !sStopping.get()) {
                    committed[0] = root.captureFrame(unmerged) == HostViewRoot.TraversalOutcome.COMMITTED;
                }
            } catch (Throwable t) {
                t.printStackTrace(System.err);
            } finally {
                latch.countDown();
            }
        })) return false;
        try {
            return latch.await(waitMs, TimeUnit.MILLISECONDS) && committed[0];
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return false;
        }
    }

    /**
     * Graded wait-idle synchronization matching Artlet idle modes:
     *   - IDLE_MAIN (0):   flushes current main Looper queue barrier without forcing extra VSYNC ticks.
     *   - IDLE_FRAME (1):  pumps one pending VSYNC + Choreographer frame and commits updated snapshot.
     *   - IDLE_UI (2/3):   pumps VSYNC/recomposition/traversals until quiescent (or reports continuous animation).
     *   - IDLE_STABLE (4): achieves UI quiescence and verifies two consecutive frames yield identical tree JSON.
     *
     * Returns "<0|1>:<diagnostic_reason>" so C++ ControlServer reports exact idle status and reason.
     */
    public static String waitIdle(final int mode, final int timeoutMs) {
        Handler handler = sMainHandler;
        if (handler == null || sStopping.get()) {
            return "0:not_running";
        }
        if (sRuntimeErrorSeq.get() > 0L) {
            return "0:app_error:" + sLastRuntimeError;
        }
        final long deadlineNs = System.nanoTime() + Math.max(100, timeoutMs) * 1_000_000L;

        if (mode == IDLE_MAIN) {
            return syncMainLooperBarrier(remainingMs(deadlineNs))
                    ? "1:idle_main_looper"
                    : "0:timeout_sync_main_looper";
        }

        if (mode == IDLE_FRAME) {
            if (!pumpOneVsyncCycle(remainingMs(deadlineNs))) {
                return "0:timeout_frame_vsync";
            }
            return forceCommitFrame(remainingMs(deadlineNs))
                    ? "1:idle_frame_committed"
                    : "0:timeout_frame_commit";
        }

        // IDLE_UI / IDLE_TEST / IDLE_STABLE: drain Compose recomposition, Choreographer traversals,
        // Activity transitions, and finite real-time animations (such as LazyColumn fling decay).
        final int maxQuiesceTicks = 90;
        boolean quiescent = false;
        for (int tick = 0; tick < maxQuiesceTicks; tick++) {
            int rem = remainingMs(deadlineNs);
            if (rem <= 0) {
                return "0:timeout_waiting_ui_quiescence";
            }
            if (!pumpOneVsyncCycle(rem)) {
                return "0:timeout_sync_main_looper";
            }
            if (!forceCommitFrame(remainingMs(deadlineNs))) {
                return sRuntimeErrorSeq.get() > 0L
                        ? ("0:app_error:" + sLastRuntimeError)
                        : "0:timeout_frame_commit";
            }
            IdleSample sample = captureIdleSampleOnMain(remainingMs(deadlineNs), false);
            if (sample == null) {
                return "0:timeout_sync_main_looper";
            }
            if (!sample.pendingVsync && !sample.pendingTraversal) {
                quiescent = true;
                break;
            }
            if (!HostVsyncScheduler.isControlledClock()
                    && (sample.pendingVsync || sample.pendingTraversal)) {
                long sleepMs = Math.min(16L, remainingMs(deadlineNs));
                if (sleepMs > 0) {
                    try {
                        Thread.sleep(sleepMs);
                    } catch (InterruptedException e) {
                        Thread.currentThread().interrupt();
                        return "0:interrupted";
                    }
                }
            }
        }

        if (mode != IDLE_STABLE) {
            return quiescent ? "1:idle_ui_quiescent" : "1:idle_ui_bounded_active_vsync";
        }

        // A fling or RenderNode animation can resume after a quiet tick. Keep the original deadline
        // while requiring two consecutive quiescent samples (same root generation, semantics tree,
        // full-frame visual RGBA fingerprint, and zero pending VSYNC or traversal work on both).
        final boolean applicationOnly = (sProcess != null && sProcess.deviceState.applicationOnly);
        IdleSample first = captureIdleSampleOnMain(remainingMs(deadlineNs), true);
        if (first == null) {
            return "0:timeout_stable_check";
        }
        while (true) {
            int rem = remainingMs(deadlineNs);
            if (rem <= 0) {
                return "0:tree_still_changing";
            }
            if (!HostVsyncScheduler.isControlledClock() && (first.pendingVsync || first.pendingTraversal)) {
                long sleepMs = Math.min(16L, rem);
                if (sleepMs > 0) {
                    try {
                        Thread.sleep(sleepMs);
                    } catch (InterruptedException e) {
                        Thread.currentThread().interrupt();
                        return "0:interrupted";
                    }
                }
            }
            if (!pumpOneVsyncCycle(remainingMs(deadlineNs)) || !forceCommitFrame(remainingMs(deadlineNs))) {
                return sRuntimeErrorSeq.get() > 0L
                        ? ("0:app_error:" + sLastRuntimeError)
                        : "0:timeout_stable_check";
            }
            IdleSample next = captureIdleSampleOnMain(remainingMs(deadlineNs), true);
            if (next == null) {
                return "0:timeout_stable_check";
            }
            boolean rootGenStable = applicationOnly
                    ? (first.rootGeneration == 0L && next.rootGeneration == 0L)
                    : (next.rootGeneration != 0L && next.rootGeneration == first.rootGeneration);
            if (rootGenStable
                    && !first.pendingVsync
                    && !first.pendingTraversal
                    && !next.pendingVsync
                    && !next.pendingTraversal
                    && next.treeJson.equals(first.treeJson)
                    && next.frameFingerprint == first.frameFingerprint) {
                return "1:idle_stable";
            }
            first = next;
        }
    }

    private static final class IdleSample {
        final boolean pendingVsync;
        final boolean pendingTraversal;
        final long rootGeneration;
        final String treeJson;
        final long frameFingerprint;

        IdleSample(boolean pendingVsync,
                   boolean pendingTraversal,
                   long rootGeneration,
                   String treeJson,
                   long frameFingerprint) {
            this.pendingVsync = pendingVsync;
            this.pendingTraversal = pendingTraversal;
            this.rootGeneration = rootGeneration;
            this.treeJson = treeJson;
            this.frameFingerprint = frameFingerprint;
        }
    }

    private static IdleSample captureIdleSampleOnMain(int timeoutMs, boolean checkStability) {
        Handler handler = sMainHandler;
        if (handler == null || timeoutMs <= 0) return null;
        final CountDownLatch latch = new CountDownLatch(1);
        final IdleSample[] out = new IdleSample[1];
        handler.post(() -> {
            try {
                HostViewRoot root = getActiveViewRoot();
                boolean pendingVsync = HostVsyncScheduler.hasPendingVsync()
                        || HostVsyncScheduler.hasInFlightChoreographerFrame();
                boolean pendingTraversal = (root != null
                        && (root.hasPendingTraversal() || root.hasChildSurfaceDirtyPending()));
                long gen = root != null ? root.getRootGeneration() : 0L;
                boolean compareFrame = checkStability && !pendingVsync && !pendingTraversal;
                String tree = compareFrame && root != null
                        ? root.dumpTreeJson(false) : "[]";
                long fp = 0L;
                if (compareFrame) {
                    try {
                        fp = NativeBridge.nativeGetLastFrameFingerprint();
                    } catch (Throwable ignored) {
                        // Standalone Java test without NativeBridge.
                    }
                }
                out[0] = new IdleSample(pendingVsync, pendingTraversal, gen, tree, fp);
            } finally {
                latch.countDown();
            }
        });
        try {
            return latch.await(Math.max(100, timeoutMs), TimeUnit.MILLISECONDS) ? out[0] : null;
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return null;
        }
    }

    private static int remainingMs(long deadlineNs) {
        long rem = (deadlineNs - System.nanoTime()) / 1_000_000L;
        return (int) Math.max(0L, Math.min(Integer.MAX_VALUE, rem));
    }

    private static boolean syncMainLooperBarrier(int timeoutMs) {
        Handler handler = sMainHandler;
        if (handler == null || timeoutMs <= 0) return false;
        CountDownLatch latch = new CountDownLatch(1);
        handler.post(latch::countDown);
        try {
            return latch.await(Math.max(50, timeoutMs), TimeUnit.MILLISECONDS);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return false;
        }
    }

    private static boolean pumpOneVsyncCycle(int timeoutMs) {
        Handler handler = sMainHandler;
        if (handler == null || timeoutMs <= 0) return false;
        CountDownLatch latch = new CountDownLatch(1);
        handler.post(() -> {
            try {
                HostVsyncScheduler.pumpPendingVsync();
                // Yield through the Looper so Choreographer's posted FrameDisplayEventReceiver.run(),
                // posted Activity transitions, and Compose's AndroidUiDispatcher frame callbacks run.
                handler.post(() -> handler.post(latch::countDown));
            } catch (Throwable t) {
                t.printStackTrace(System.err);
                latch.countDown();
            }
        });
        try {
            return latch.await(Math.max(100, timeoutMs), TimeUnit.MILLISECONDS);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return false;
        }
    }

    private static boolean forceCommitFrame(int timeoutMs) {
        Handler handler = sMainHandler;
        if (handler == null || timeoutMs <= 0) return false;
        CountDownLatch latch = new CountDownLatch(1);
        final boolean[] ok = new boolean[]{false};
        final long errSeqBefore = sRuntimeErrorSeq.get();
        handler.post(() -> {
            try {
                if (sRuntimeErrorSeq.get() != errSeqBefore) {
                    ok[0] = false;
                    return;
                }
                HostViewRoot root = getActiveViewRoot();
                if (root == null) {
                    ok[0] = true;
                } else {
                    long seq = Math.max(sCompletedInputSeq.get(), root.getLastCommittedInputSeq());
                    HostViewRoot.TraversalOutcome outcome = root.performTraversalsNow(
                            seq, true, NativeBridge.FRAME_CAUSE_WAIT_IDLE_FORCED);
                    if ((outcome == HostViewRoot.TraversalOutcome.FAILED
                            || outcome == HostViewRoot.TraversalOutcome.INACTIVE)
                            && sRuntimeErrorSeq.get() == errSeqBefore) {
                        reportUncaughtError("forceCommitFrame",
                                new IllegalStateException("Forced frame commit failed (" + outcome + ")"));
                    }
                    ok[0] = (outcome != HostViewRoot.TraversalOutcome.FAILED
                            && outcome != HostViewRoot.TraversalOutcome.INACTIVE)
                            && (sRuntimeErrorSeq.get() == errSeqBefore);
                }
            } catch (Throwable t) {
                reportUncaughtError("forceCommitFrame", t);
            } finally {
                latch.countDown();
            }
        });
        try {
            return latch.await(Math.max(100, timeoutMs), TimeUnit.MILLISECONDS) && ok[0];
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return false;
        }
    }

    private interface InputAction {
        void run(HostViewRoot root);
    }

    private static boolean dispatchInputAndCommit(final long inputSeq, final InputAction action) {
        Handler handler = sMainHandler;
        if (handler == null || sStopping.get()) {
            return false;
        }
        final GestureLatch latch = new GestureLatch(inputSeq);
        final boolean[] ok = new boolean[]{false};
        final long errSeqBefore = sRuntimeErrorSeq.get();
        handler.post(() -> {
            try {
                flushPendingScroll();
                HostViewRoot root = getActiveViewRoot();
                if (root != null) {
                    action.run(root);
                    latch.delivered();
                    // Drain 3 main-Looper turns + VSYNC pumps so View.post(mPerformClick), posted
                    // startActivity/finish/recreate transitions, and Compose recompositions settle
                    // before committing the active foreground Activity's HostViewRoot.
                    finishGestureAndCommit(handler, inputSeq, errSeqBefore, ok, latch, 3);
                    return;
                }
            } catch (Throwable t) {
                reportUncaughtError("dispatchInput", t);
            }
            latch.countDown();
        });
        return latch.awaitCommit(0) && ok[0];
    }

    private static boolean dispatchInteractiveInput(final long inputSeq, final InputAction action) {
        Handler handler = sMainHandler;
        if (handler == null || sStopping.get()) {
            return false;
        }
        final CountDownLatch latch = new CountDownLatch(1);
        final boolean[] ok = new boolean[]{false};
        final long errSeqBefore = sRuntimeErrorSeq.get();
        handler.post(() -> {
            try {
                flushPendingScroll();
                HostViewRoot root = getActiveViewRoot();
                if (root != null) {
                    action.run(root);
                }
                recordCompletedInputSeq(inputSeq);
                scheduleOrAckInteractiveInput(getActiveViewRoot(), inputSeq);
                ok[0] = (sRuntimeErrorSeq.get() == errSeqBefore);
            } catch (Throwable t) {
                reportUncaughtError("dispatchInteractiveInput", t);
            } finally {
                latch.countDown();
            }
        });
        try {
            return latch.await(5, TimeUnit.SECONDS) && ok[0];
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return false;
        }
    }

    /**
     * Resizes the virtual Android display and dispatches an Android Freeform configuration change
     * (either in-place Activity.onConfigurationChanged + View/Compose relayout, or full Activity
     * recreate retaining ViewModels, strictly governed by ActivityInfo.configChanges).
     *
     * @return JSON-safe mode string ("in_place", "recreated", "unchanged", or "" on failure).
     */
    public static String resizeDisplay(final int width,
                                       final int height,
                                       final int dpi,
                                       final boolean enableFreeform,
                                       final boolean interactive,
                                       final long inputSeq) {
        Handler handler = sMainHandler;
        ArtletProcess proc = sProcess;
        if (handler == null || proc == null || sStopping.get()) {
            return "";
        }
        final CountDownLatch latch = new CountDownLatch(1);
        final String[] outMode = new String[]{""};
        final long errSeqBefore = sRuntimeErrorSeq.get();
        handler.post(() -> {
            try {
                flushPendingScroll();
                ArtletProcess cur = sProcess;
                if (cur != null && !sStopping.get()) {
                    if (inputSeq > 0L) {
                        recordCompletedInputSeq(inputSeq);
                    }
                    String mode = cur.activityManager.applyDisplayConfigurationChange(
                            width, height, dpi, enableFreeform, !interactive, inputSeq);
                    if (inputSeq > 0L) {
                        if (interactive) {
                            scheduleOrAckInteractiveInput(getActiveViewRoot(), inputSeq);
                        } else if ("unchanged".equals(mode) || getActiveViewRoot() == null) {
                            ackAwaitingInputSeqs();
                        }
                    }
                    if (sRuntimeErrorSeq.get() == errSeqBefore) {
                        outMode[0] = mode != null ? mode : "in_place";
                    }
                }
            } catch (Throwable t) {
                reportUncaughtError("resizeDisplay", t);
            } finally {
                latch.countDown();
            }
        });
        try {
            long waitMs = interactive ? 3000L : 10000L;
            if (!latch.await(waitMs, TimeUnit.MILLISECONDS)) {
                return "";
            }
            return outMode[0];
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return "";
        }
    }

    private static void scheduleOrAckInteractiveInput(HostViewRoot root, long inputSeq) {
        if (root == null || !root.isActive()) {
            ackAwaitingInputSeqs();
            return;
        }
        root.syncPendingInputSeq(inputSeq);
        if (root.hasPendingTraversal()
                || root.hasChildSurfaceDirtyPending()
                || HostVsyncScheduler.hasPendingVsync()
                || HostVsyncScheduler.hasInFlightChoreographerFrame()) {
            // Ensure CALLBACK_TRAVERSAL runs after any pending Choreographer animation/recomposition
            // callback so awaiting inputSeqs are either committed with the updated frame or
            // explicitly acknowledged if the traversal turns out SKIPPED_CLEAN.
            root.scheduleTraversals();
        } else {
            // No-op interactive event (e.g. MOVE/CANCEL outside active touch or already committed):
            // acknowledge awaiting inputSeqs immediately so wait-idle never stalls waiting for a commit.
            ackAwaitingInputSeqs();
        }
    }

    // Some apps dispatch messages inside a second Looper.loop() and retry
    // forever on normal return. Unwind those nested calls after queue shutdown.
    private static final class MainLoopExit extends Error {
        MainLoopExit() { super(null, null, false, false); }
    }

    private static boolean inNestedLoop() {
        int depth = 0;
        for (StackTraceElement frame : Thread.currentThread().getStackTrace()) {
            if (Looper.class.getName().equals(frame.getClassName())
                    && "loop".equals(frame.getMethodName()) && ++depth > 1) return true;
        }
        return false;
    }

    public static void requestStop() {
        if (!sStopping.compareAndSet(false, true)) {
            return;
        }
        Handler handler = sMainHandler;
        Looper looper = sMainLooper;
        if (handler != null && looper != null) {
            handler.post(() -> {
                try {
                    flushPendingScroll();
                    // A render Looper may already be waiting for this pulse
                    // while onPause waits for the renderer to acknowledge it.
                    HostVsyncScheduler.pumpPendingVsync();
                    // Detach MessageQueue FD listener on the main Looper BEFORE looper.quit()
                    // so legacy MessageQueue never dereferences a disposed native mPtr.
                    HostVsyncScheduler.shutdown();
                    ArtletProcess proc = sProcess;
                    sProcess = null;
                    if (proc != null) {
                        proc.shutdown();
                    }
                    ackAwaitingInputSeqs();
                } catch (Throwable t) {
                    reportUncaughtError("requestStop", t);
                } finally {
                    HostVsyncScheduler.shutdown();
                    try {
                        Field qAllowed = android.os.MessageQueue.class.getDeclaredField("mQuitAllowed");
                        qAllowed.setAccessible(true);
                        qAllowed.setBoolean(looper.getQueue(), true);
                    } catch (Throwable ignored) {
                        // Best-effort unlock for host main Looper shutdown.
                    }
                    looper.quit();
                    if (inNestedLoop()) throw new MainLoopExit();
                }
            });
        }
    }

    private static void installNetworkSecurityConfig(Context appContext) {
        try {
            Class<?> nscpCls = Class.forName("android.security.net.config.NetworkSecurityConfigProvider");
            if (java.security.Security.getProvider("AndroidNSSP") == null) {
                Method install = nscpCls.getMethod("install", Context.class);
                install.invoke(null, appContext);
            } else {
                Method handle = nscpCls.getMethod("handleNewApplication", Context.class);
                handle.invoke(null, appContext);
            }
        } catch (Throwable t) {
            System.err.println("[Artlet][TLS] Warning installing NetworkSecurityConfigProvider: " + t);
        }
    }

    private static Object installActivityThread(Application app,
                                                HostContext appContext,
                                                Instrumentation instr,
                                                String processName,
                                                List<ProviderInfo> providers) throws Exception {
        Class<?> atCls = Class.forName("android.app.ActivityThread");
        Constructor<?> atCtor = atCls.getDeclaredConstructor();
        atCtor.setAccessible(true);
        Object at = atCtor.newInstance();

        Class<?> bindDataCls = Class.forName("android.app.ActivityThread$AppBindData");
        Constructor<?> bdCtor = bindDataCls.getDeclaredConstructor();
        bdCtor.setAccessible(true);
        Object bindData = bdCtor.newInstance();
        setField(bindDataCls, bindData, "processName", processName);
        setField(bindDataCls, bindData, "appInfo", appContext.getApplicationInfo());
        setField(bindDataCls, bindData, "providers", providers);

        setField(atCls, at, "mInitialApplication", app);
        setField(atCls, at, "mInstrumentation", instr);
        setField(atCls, at, "mBoundApplication", bindData);
        try {
            Method basicInit = Instrumentation.class.getDeclaredMethod("basicInit", atCls);
            basicInit.setAccessible(true);
            basicInit.invoke(instr, at);
        } catch (Throwable ignored) {
            setField(Instrumentation.class, instr, "mThread", at);
        }

        if (processName != null && !processName.isEmpty()) {
            setField(android.os.Process.class, null, "sArgV0", processName);
        }

        Field currentField = atCls.getDeclaredField("sCurrentActivityThread");
        currentField.setAccessible(true);
        currentField.set(null, at);
        // The first HostContext was created before sCurrentActivityThread was published.
        Context base = appContext.getBaseContext();
        setField(base.getClass(), base, "mMainThread", at);

        // Eagerly seed ActivityThread.sPackageManager / sPermissionManager (matching AOSP
        // ActivityThread.handleBindApplication()) so guest reflection/JNI inspecting
        // ActivityThread.sPackageManager directly never observes null.
        try {
            atCls.getMethod("getPackageManager").invoke(null);
        } catch (Throwable ignored) {
        }
        try {
            atCls.getMethod("getPermissionManager").invoke(null);
        } catch (Throwable ignored) {
        }
        seedSystemContext(atCls, at, appContext);

        try {
            Field hField = atCls.getDeclaredField("mH");
            hField.setAccessible(true);
            Object h = hField.get(at);
            Field mainH = atCls.getDeclaredField("sMainThreadHandler");
            mainH.setAccessible(true);
            mainH.set(null, h != null ? h : sMainHandler);

            // Intercept ActivityThread$H.RELAUNCH_ACTIVITY so Activity.recreate() delegates
            // directly into HostActivityManager without requiring system_server IPC.
            if (h instanceof Handler) {
                final int relaunchWhat = resolveRelaunchActivityWhat();
                Field cbField = Handler.class.getDeclaredField("mCallback");
                cbField.setAccessible(true);
                cbField.set(h, (Handler.Callback) msg -> {
                    if (msg.what == relaunchWhat && msg.obj instanceof IBinder) {
                        ArtletProcess proc = sProcess;
                        if (proc != null) {
                            proc.activityManager.recreateActivity((IBinder) msg.obj);
                            return true;
                        }
                    }
                    return false;
                });
            }
        } catch (Throwable ignored) {
            // Optional across Android versions.
        }

        return at;
    }

    /**
     * Pre-seeds ActivityThread.mSystemContext with a wired ContextImpl so guest code and SDKs
     * reflecting ActivityThread.currentActivityThread().getSystemContext() (e.g. to obtain
     * PackageManager / ApplicationInfo / resources) succeed without triggering
     * SystemServiceRegistry.<clinit> on APEX framework jars absent from the host Runtime Pack.
     */
    private static void seedSystemContext(Class<?> atCls, Object at, HostContext appContext) {
        try {
            Class<?> ctxImplCls = Class.forName("android.app.ContextImpl");
            Class<?> unsafeCls = Class.forName("sun.misc.Unsafe");
            Field theUnsafeField = unsafeCls.getDeclaredField("theUnsafe");
            theUnsafeField.setAccessible(true);
            Object unsafe = theUnsafeField.get(null);
            Method alloc = unsafeCls.getMethod("allocateInstance", Class.class);
            Object sysCtx = alloc.invoke(unsafe, ctxImplCls);

            Class<?> loadedApkCls = Class.forName("android.app.LoadedApk");
            Constructor<?> laCtor = loadedApkCls.getDeclaredConstructor(atCls);
            laCtor.setAccessible(true);
            Object sysLoadedApk = laCtor.newInstance(at);

            Object sysResources = null;
            try {
                Method getRes = loadedApkCls.getDeclaredMethod("getResources");
                getRes.setAccessible(true);
                sysResources = getRes.invoke(sysLoadedApk);
            } catch (Throwable ignored) {
            }
            if (sysResources == null) {
                sysResources = appContext.getResources();
            }

            setField(ctxImplCls, sysCtx, "mOuterContext", sysCtx);
            setField(ctxImplCls, sysCtx, "mMainThread", at);
            setField(ctxImplCls, sysCtx, "mPackageInfo", sysLoadedApk);
            setField(ctxImplCls, sysCtx, "mUser", android.os.Process.myUserHandle());
            setField(ctxImplCls, sysCtx, "mResources", sysResources);
            setField(ctxImplCls, sysCtx, "mBasePackageName", "android");
            String opPkg = appContext.getPackageName();
            setField(ctxImplCls, sysCtx, "mOpPackageName",
                    (opPkg != null && !opPkg.isEmpty()) ? opPkg : "android");
            setField(ctxImplCls, sysCtx, "mPackageManager", appContext.getPackageManager());
            setField(ctxImplCls, sysCtx, "mContextType", 4); // CONTEXT_TYPE_SYSTEM_OR_SYSTEM_UI
            setField(ctxImplCls, sysCtx, "mServiceCache", new Object[0]);
            setField(ctxImplCls, sysCtx, "mServiceInitializationStateArray", new byte[0]);
            try {
                Class<?> rmCls = Class.forName("android.app.ResourcesManager");
                Object rm = rmCls.getMethod("getInstance").invoke(null);
                setField(ctxImplCls, sysCtx, "mResourcesManager", rm);
            } catch (Throwable ignored) {
            }
            try {
                setField(ctxImplCls, sysCtx, "mParams",
                        new android.content.ContextParams.Builder().build());
            } catch (Throwable ignored) {
            }
            try {
                setField(ctxImplCls, sysCtx, "mAttributionSource", appContext.getAttributionSource());
            } catch (Throwable ignored) {
            }
            try {
                Class<?> acrCls = Class.forName("android.app.ContextImpl$ApplicationContentResolver");
                Constructor<?> acrCtor = acrCls.getDeclaredConstructor(Context.class, atCls);
                acrCtor.setAccessible(true);
                setField(ctxImplCls, sysCtx, "mContentResolver", acrCtor.newInstance(sysCtx, at));
            } catch (Throwable ignored) {
            }
            for (String lockName : new String[]{
                    "mThemeLock", "mDatabasesDirLock", "mPreferencesDirLock", "mFilesDirLock",
                    "mCratesDirLock", "mNoBackupFilesDirLock", "mCacheDirLock",
                    "mCodeCacheDirLock", "mMiscDirsLock", "mDeviceIdListenerLock"}) {
                setField(ctxImplCls, sysCtx, lockName, new Object());
            }

            setField(atCls, at, "mSystemContext", sysCtx);
        } catch (Throwable t) {
            System.err.println("[Artlet][ActivityThread] Warning seeding mSystemContext: " + t);
        }
    }

    /**
     * Constructs and registers a LoadedApk for the guest application, wiring it into
     * ActivityThread.mBoundApplication.info and ActivityThread.mPackages so both framework
     * ContextImpl lookups and guest reflection (e.g. Application.mLoadedApk -> mActivityThread
     * -> mActivities) observe a consistent Android process model without re-instantiating
     * AppComponentFactory.
     */
    @SuppressWarnings("unchecked")
    private static Object bindAppLoadedApk(Object activityThread,
                                           Application app,
                                           ApplicationInfo appInfo,
                                           ClassLoader appClassLoader,
                                           Resources appResources,
                                           AppComponentFactory appFactory) {
        if (activityThread == null || appInfo == null) return null;
        try {
            Class<?> atCls = Class.forName("android.app.ActivityThread");
            Class<?> loadedApkCls = Class.forName("android.app.LoadedApk");
            Class<?> compatCls = Class.forName("android.content.res.CompatibilityInfo");
            Field defaultCompatField = compatCls.getDeclaredField("DEFAULT_COMPATIBILITY_INFO");
            defaultCompatField.setAccessible(true);
            Object defaultCompat = defaultCompatField.get(null);

            // Pass null baseLoader so LoadedApk does not instantiate a second AppComponentFactory;
            // we wire the already-created factory, class loader, and resources immediately below.
            Constructor<?> ctor = loadedApkCls.getDeclaredConstructor(
                    atCls, ApplicationInfo.class, compatCls, ClassLoader.class,
                    boolean.class, boolean.class, boolean.class);
            ctor.setAccessible(true);
            Object loadedApk = ctor.newInstance(
                    activityThread, appInfo, defaultCompat, null, false, true, false);

            setField(loadedApkCls, loadedApk, "mAppComponentFactory", appFactory);
            setField(loadedApkCls, loadedApk, "mDefaultClassLoader", appClassLoader);
            setField(loadedApkCls, loadedApk, "mClassLoader", appClassLoader);
            setField(loadedApkCls, loadedApk, "mResources", appResources);
            setField(loadedApkCls, loadedApk, "mApplication", app);

            try {
                Field appsField = loadedApkCls.getDeclaredField("sApplications");
                appsField.setAccessible(true);
                Object appsObj = appsField.get(null);
                if (appsObj instanceof Map && appInfo.packageName != null) {
                    synchronized (appsObj) {
                        ((Map<String, Application>) appsObj).put(appInfo.packageName, app);
                    }
                }
            } catch (Throwable ignored) {
                // Optional across Android versions.
            }

            try {
                Field boundField = atCls.getDeclaredField("mBoundApplication");
                boundField.setAccessible(true);
                Object bindData = boundField.get(activityThread);
                if (bindData != null) {
                    setField(bindData.getClass(), bindData, "info", loadedApk);
                }
            } catch (Throwable ignored) {
            }

            try {
                Field pkgsField = atCls.getDeclaredField("mPackages");
                pkgsField.setAccessible(true);
                Object pkgsObj = pkgsField.get(activityThread);
                if (pkgsObj instanceof Map && appInfo.packageName != null) {
                    synchronized (pkgsObj) {
                        ((Map<String, WeakReference<Object>>) pkgsObj).put(
                                appInfo.packageName, new WeakReference<>(loadedApk));
                    }
                }
            } catch (Throwable ignored) {
            }

            return loadedApk;
        } catch (Throwable t) {
            System.err.println("[Artlet][ActivityThread] Warning binding app LoadedApk: " + t);
            return null;
        }
    }

    private static int resolveRelaunchActivityWhat() {
        try {
            Class<?> hCls = Class.forName("android.app.ActivityThread$H");
            Field f = hCls.getDeclaredField("RELAUNCH_ACTIVITY");
            f.setAccessible(true);
            return f.getInt(null);
        } catch (Throwable ignored) {
            return 160;  // Standard Android 17 ActivityThread.H.RELAUNCH_ACTIVITY
        }
    }

    private static final class ArtletInstrumentation extends Instrumentation {
        private volatile AppComponentFactory mFactory;

        void setAppComponentFactory(AppComponentFactory factory) {
            mFactory = factory;
        }

        @Override
        public android.app.Activity newActivity(ClassLoader cl, String className, Intent intent)
                throws InstantiationException, IllegalAccessException, ClassNotFoundException {
            AppComponentFactory factory = mFactory;
            if (factory != null) {
                return factory.instantiateActivity(cl, className, intent);
            }
            return super.newActivity(cl, className, intent);
        }
    }

    private static AppComponentFactory createAppComponentFactory(ClassLoader cl,
                                                                 ApplicationInfo appInfo) throws Exception {
        String factoryName = appInfo != null ? appInfo.appComponentFactory : null;
        if (factoryName == null || factoryName.isEmpty()) {
            return new AppComponentFactory();
        }
        String resolved = factoryName.startsWith(".") && appInfo.packageName != null
                ? appInfo.packageName + factoryName
                : factoryName;
        Class<?> cls = cl.loadClass(resolved);
        return (AppComponentFactory) cls.getDeclaredConstructor().newInstance();
    }

    // Locale services need the app Resources before DEX is ready. The public Resources
    // constructor uses the system loader, and DrawableInflater caches that loader on
    // first use. Keep the same Resources and themes when the app factory wraps the loader.
    private static void bindResourceClassLoader(Resources resources, ClassLoader loader)
            throws ReflectiveOperationException {
        Field classLoader = Resources.class.getDeclaredField("mClassLoader");
        Field inflater = Resources.class.getDeclaredField("mDrawableInflater");
        classLoader.setAccessible(true);
        inflater.setAccessible(true);
        classLoader.set(resources, loader);
        inflater.set(resources, null);
    }

    // Set by the launcher only when the pack implements the optional host ART entry point.
    private static boolean sParallelDex;
    private static native PathClassLoader nativeCreateCachedClassLoader(
            String dexPath, String libs, ClassLoader parent, int workers);

    private static ClassLoader createAppLoader(String hostApk,
                                               String guestApk,
                                               String libs,
                                               ApkCodeCache.DexFiles cached) {
        ClassLoader parent = ArtletBootstrap.class.getClassLoader();
        if (cached != null) {
            try {
                String path = android.text.TextUtils.join(File.pathSeparator, cached.files);
                NativeBridge.markStartup("dex_open_begin");
                PathClassLoader loader = sParallelDex && cached.workers >= 2
                        ? nativeCreateCachedClassLoader(path, libs, parent, cached.workers) : null;
                if (loader == null) loader = new PathClassLoader(path, libs, parent);
                NativeBridge.markStartup("dex_open_end");
                // Raw DEX elements have no resource ZIP. Associate the guest APK mount
                // with the first element exactly once, before publishing the loader.
                // Fail closed if the host libcore layout or the DEX count differs.
                Field listField = dalvik.system.BaseDexClassLoader.class.getDeclaredField("pathList");
                listField.setAccessible(true);
                Object list = listField.get(loader);
                Field elementsField = list.getClass().getDeclaredField("dexElements");
                elementsField.setAccessible(true);
                Object[] elements = (Object[]) elementsField.get(list);
                if (elements.length != cached.files.size()) throw new IllegalStateException("Incomplete DEX");
                Class<?> element = elements[0].getClass();
                Field dex = element.getDeclaredField("dexFile");
                dex.setAccessible(true);
                for (Object item : elements) {
                    if (dex.get(item) == null) throw new IllegalStateException("Missing DEX");
                }
                Constructor<?> ctor = element.getDeclaredConstructor(dex.getType(), File.class);
                ctor.setAccessible(true);
                elements[0] = ctor.newInstance(dex.get(elements[0]), new File(guestApk));
                NativeBridge.markStartup(cached.reused ? "dex_cache_hit" : "dex_cache_filled");
                return loader;
            } catch (ReflectiveOperationException | RuntimeException | LinkageError e) {
                System.err.println("[Artlet][Bootstrap] Falling back to APK class loader: " + e);
            }
        }
        return new PathClassLoader(hostApk, libs, parent);
    }

    public static void dumpStartupTimeout() {
        try {
            Looper looper = sMainLooper;
            Thread mainThread = looper != null ? looper.getThread() : null;
            StringBuilder sb = new StringBuilder();
            sb.append("[Artlet][StartupTimeout] Main thread stack:\n");
            if (mainThread != null) {
                sb.append("  thread=").append(mainThread.getName())
                        .append(" state=").append(mainThread.getState()).append('\n');
                StackTraceElement[] frames = mainThread.getStackTrace();
                for (int i = 0; i < Math.min(frames.length, 48); i++) {
                    sb.append("    at ").append(frames[i]).append('\n');
                }
            } else {
                sb.append("  (main looper not initialized)\n");
            }
            for (java.util.Map.Entry<Thread, StackTraceElement[]> e : Thread.getAllStackTraces().entrySet()) {
                Thread t = e.getKey();
                if (t == mainThread || t == Thread.currentThread()) continue;
                StackTraceElement[] st = e.getValue();
                if (st == null || st.length == 0) continue;
                boolean idle = false;
                for (StackTraceElement frame : st) {
                    String s = frame.toString();
                    if (s.contains("ThreadPoolExecutor.getTask")
                            || s.contains("MessageQueue.nativePollOnce")
                            || s.contains("ReferenceQueueDaemon")
                            || s.contains("FinalizerDaemon")
                            || s.contains("FinalizerWatchdogDaemon")
                            || s.contains("ScheduledThreadPoolExecutor$DelayedWorkQueue.take")) {
                        idle = true;
                        break;
                    }
                }
                if (idle) continue;
                sb.append("  thread=").append(t.getName())
                        .append(" state=").append(t.getState()).append('\n');
                for (int i = 0; i < Math.min(st.length, 24); i++) {
                    sb.append("    at ").append(st[i]).append('\n');
                }
            }
            System.err.print(sb.toString());
            System.err.flush();
        } catch (Throwable ignored) {
        }
    }

    private static void setField(Class<?> cls, Object target, String fieldName, Object value) {
        try {
            Field f = cls.getDeclaredField(fieldName);
            f.setAccessible(true);
            f.set(target, value);
        } catch (Throwable t) {
            System.err.println("[Artlet][ActivityThread] Warning setting " + fieldName + ": " + t);
        }
    }
}
