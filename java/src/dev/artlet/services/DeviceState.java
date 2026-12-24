package dev.artlet.services;

import android.content.res.Configuration;
import android.util.DisplayMetrics;

import java.io.File;
import java.util.Locale;

/**
 * Single authoritative source of host device identity, display geometry, and storage roots
 * shared across HostContext, HostWindowManager, Resources, and Service facades.
 */
public final class DeviceState {
    public final boolean applicationOnly;
    public volatile int widthPx;
    public volatile int heightPx;
    public volatile int densityDpi;
    public volatile float density;
    public volatile boolean freeformMode;
    public final int logicalUid;
    /** Container root passed via --data-dir (never mounted as a guest tree). */
    public final File containerDir;
    /** App-visible internal storage root (<container>/app, mounted as /data/data/<pkg>). */
    public final File dataDir;
    /** Host-owned metadata/cache subtree (<container>/host; secure/ and aot/ are never mounted). */
    public final File hostDir;
    public final String packageName;
    public final String apkPath;
    /** Guest-visible canonical Android storage and APK paths (valid after HostProcfs.install). */
    public final File guestDataDir;
    public final File guestDeviceProtectedDataDir;
    public final File guestSharedStorageDir;
    public final String guestApkPath;
    private volatile String mProcessName;

    public static final int DEFAULT_WIDTH_PX = 1080;
    public static final int DEFAULT_HEIGHT_PX = 2400;
    public static final int DEFAULT_DENSITY_DPI = DisplayMetrics.DENSITY_420;
    public static final int MIN_DISPLAY_PX = 240;
    public static final int MAX_DISPLAY_PX = 4096;
    public static final int MIN_DENSITY_DPI = 120;
    public static final int MAX_DENSITY_DPI = 640;

    public DeviceState(int widthPx,
                       int heightPx,
                       int densityDpi,
                       int logicalUid,
                       File dataDir,
                       String packageName,
                       String apkPath,
                       boolean applicationOnly) {
        this.applicationOnly = applicationOnly;
        this.widthPx = clampDisplayPx(widthPx > 0 ? widthPx : DEFAULT_WIDTH_PX);
        this.heightPx = clampDisplayPx(heightPx > 0 ? heightPx : DEFAULT_HEIGHT_PX);
        this.densityDpi = clampDensityDpi(densityDpi > 0 ? densityDpi : DEFAULT_DENSITY_DPI);
        this.density = this.densityDpi / 160.0f;
        this.freeformMode = "freeform".equalsIgnoreCase(System.getProperty("artlet.window_mode", ""));
        this.logicalUid = logicalUid >= 10000 ? logicalUid : 10000;
        this.containerDir = dataDir;
        this.dataDir = new File(dataDir, "app");
        this.hostDir = new File(dataDir, "host");
        this.containerDir.mkdirs();
        this.dataDir.mkdirs();
        this.hostDir.mkdirs();
        this.packageName = (packageName != null && !packageName.isEmpty())
                ? packageName : "dev.artlet.app";
        this.apkPath = apkPath != null ? apkPath : "";
        this.guestDataDir = new File("/data/user/0/" + this.packageName);
        this.guestDeviceProtectedDataDir = new File("/data/user_de/0/" + this.packageName);
        this.guestSharedStorageDir = new File("/storage/emulated/0");
        this.guestApkPath = "/data/app/" + this.packageName + "/base.apk";
        this.mProcessName = this.packageName;
    }

    public static int clampDisplayPx(int px) {
        return Math.max(MIN_DISPLAY_PX, Math.min(MAX_DISPLAY_PX, px));
    }

    public static int clampDensityDpi(int dpi) {
        return Math.max(MIN_DENSITY_DPI, Math.min(MAX_DENSITY_DPI, dpi));
    }

    public synchronized boolean updateDisplay(int newWidthPx,
                                              int newHeightPx,
                                              int newDensityDpi,
                                              boolean enableFreeform) {
        int clampedW = clampDisplayPx(newWidthPx > 0 ? newWidthPx : widthPx);
        int clampedH = clampDisplayPx(newHeightPx > 0 ? newHeightPx : heightPx);
        int clampedDpi = clampDensityDpi(newDensityDpi > 0 ? newDensityDpi : densityDpi);
        boolean nextFreeform = freeformMode || enableFreeform;
        if (clampedW == widthPx && clampedH == heightPx
                && clampedDpi == densityDpi && nextFreeform == freeformMode) {
            return false;
        }
        widthPx = clampedW;
        heightPx = clampedH;
        densityDpi = clampedDpi;
        density = clampedDpi / 160.0f;
        freeformMode = nextFreeform;
        return true;
    }

    public String getProcessName() {
        return mProcessName;
    }

    public void setProcessName(String processName) {
        if (processName != null && !processName.isEmpty()) {
            mProcessName = processName;
        }
    }

    public File deviceProtectedDataDir() {
        File d = new File(containerDir, "device_protected");
        d.mkdirs();
        return d;
    }

    public File hostSystemDir() {
        File d = new File(hostDir, "system");
        d.mkdirs();
        return d;
    }

    public File hostCodeDir() {
        File d = new File(hostDir, "code");
        d.mkdirs();
        return d;
    }

    public File hostSecureDir() {
        return new File(hostDir, "secure");
    }

    public File hostWebViewDir() {
        File d = new File(hostDir, "webview");
        d.mkdirs();
        return d;
    }

    public File hostExitsDir() {
        File d = new File(hostDir, "exits");
        d.mkdirs();
        return d;
    }

    public File hostAotDir() {
        return new File(hostDir, "aot");
    }

    /**
     * Reads [totalBytes, availBytes] from Linux /proc/meminfo, falling back to a realistic
     * 4 GiB / 2 GiB virtual device envelope if /proc/meminfo is unavailable.
     */
    public long[] readMemoryInfoBytes() {
        long totalKb = -1L;
        long availKb = -1L;
        long freeKb = -1L;
        File meminfo = new File("/proc/meminfo");
        if (meminfo.isFile()) {
            try (java.io.BufferedReader br = new java.io.BufferedReader(
                    new java.io.FileReader(meminfo))) {
                String line;
                while ((line = br.readLine()) != null) {
                    if (line.startsWith("MemTotal:")) {
                        totalKb = parseMeminfoKb(line);
                    } else if (line.startsWith("MemAvailable:")) {
                        availKb = parseMeminfoKb(line);
                    } else if (line.startsWith("MemFree:")) {
                        freeKb = parseMeminfoKb(line);
                    }
                    if (totalKb >= 0 && availKb >= 0) break;
                }
            } catch (Throwable ignored) {
                // Fall back to default envelope below.
            }
        }
        long totalBytes = totalKb > 0 ? totalKb * 1024L : (4L * 1024L * 1024L * 1024L);
        long availBytes = availKb >= 0 ? availKb * 1024L
                : (freeKb >= 0 ? freeKb * 1024L : totalBytes / 2L);
        if (availBytes > totalBytes) availBytes = totalBytes;
        return new long[]{totalBytes, availBytes};
    }

    private static long parseMeminfoKb(String line) {
        int colon = line.indexOf(':');
        if (colon < 0) return -1L;
        String rest = line.substring(colon + 1).trim();
        int sp = rest.indexOf(' ');
        String num = sp > 0 ? rest.substring(0, sp) : rest;
        try {
            return Long.parseLong(num);
        } catch (NumberFormatException e) {
            return -1L;
        }
    }

    public DisplayMetrics createDisplayMetrics() {
        DisplayMetrics dm = new DisplayMetrics();
        dm.widthPixels = widthPx;
        dm.heightPixels = heightPx;
        dm.densityDpi = densityDpi;
        dm.density = density;
        dm.scaledDensity = density;
        dm.xdpi = (float) densityDpi;
        dm.ydpi = (float) densityDpi;
        // Android CompatibilityInfo.applyToDisplayMetrics() overwrites widthPixels/heightPixels
        // from noncompatWidthPixels/noncompatHeightPixels inside new Resources(assets, dm, cfg).
        setHiddenIntField(dm, "noncompatWidthPixels", widthPx);
        setHiddenIntField(dm, "noncompatHeightPixels", heightPx);
        setHiddenIntField(dm, "noncompatDensityDpi", densityDpi);
        setHiddenFloatField(dm, "noncompatDensity", density);
        setHiddenFloatField(dm, "noncompatScaledDensity", density);
        setHiddenFloatField(dm, "noncompatXdpi", (float) densityDpi);
        setHiddenFloatField(dm, "noncompatYdpi", (float) densityDpi);
        return dm;
    }

    private static void setHiddenIntField(Object target, String name, int value) {
        try {
            java.lang.reflect.Field f = target.getClass().getDeclaredField(name);
            f.setAccessible(true);
            f.setInt(target, value);
        } catch (Throwable ignored) {
            // Optional across Android versions.
        }
    }

    private static void setHiddenFloatField(Object target, String name, float value) {
        try {
            java.lang.reflect.Field f = target.getClass().getDeclaredField(name);
            f.setAccessible(true);
            f.setFloat(target, value);
        } catch (Throwable ignored) {
            // Optional across Android versions.
        }
    }

    public Configuration createConfiguration() {
        Configuration cfg = new Configuration();
        cfg.setToDefaults();
        final int w = widthPx;
        final int h = heightPx;
        final int dpi = densityDpi;
        final float dens = density;
        final boolean freeform = freeformMode;
        cfg.densityDpi = dpi;
        cfg.fontScale = 1.0f;
        int wDp = Math.max(1, Math.round(w / dens));
        int hDp = Math.max(1, Math.round(h / dens));
        int longDp = Math.max(wDp, hDp);
        int shortDp = Math.min(wDp, hDp);
        cfg.screenWidthDp = wDp;
        cfg.screenHeightDp = hDp;
        cfg.smallestScreenWidthDp = shortDp;
        cfg.orientation = w <= h
                ? Configuration.ORIENTATION_PORTRAIT
                : Configuration.ORIENTATION_LANDSCAPE;
        int sizeMask;
        if (longDp < 470) {
            sizeMask = Configuration.SCREENLAYOUT_SIZE_SMALL;
        } else if (longDp >= 960 && shortDp >= 720) {
            sizeMask = Configuration.SCREENLAYOUT_SIZE_XLARGE;
        } else if (longDp >= 640 && shortDp >= 480) {
            sizeMask = Configuration.SCREENLAYOUT_SIZE_LARGE;
        } else {
            sizeMask = Configuration.SCREENLAYOUT_SIZE_NORMAL;
        }
        int longMask = ((longDp * 3) / 5 >= (shortDp - 1))
                ? Configuration.SCREENLAYOUT_LONG_YES
                : Configuration.SCREENLAYOUT_LONG_NO;
        cfg.screenLayout = sizeMask | longMask | Configuration.SCREENLAYOUT_LAYOUTDIR_LTR;
        cfg.setLocale(Locale.US);
        // Populate hidden WindowConfiguration bounds and windowing mode (WINDOWING_MODE_FREEFORM=5
        // or WINDOWING_MODE_FULLSCREEN=1) so ViewConfiguration, WindowMetrics, Activity.isInMultiWindowMode(),
        // and Jetpack Compose Adaptive / WindowSizeClass observe accurate Android desktop windowing.
        try {
            java.lang.reflect.Field wcField = Configuration.class.getField("windowConfiguration");
            Object wc = wcField.get(cfg);
            if (wc != null) {
                android.graphics.Rect screenRect = new android.graphics.Rect(0, 0, w, h);
                Class<?> wcCls = wc.getClass();
                wcCls.getMethod("setMaxBounds", android.graphics.Rect.class).invoke(wc, screenRect);
                wcCls.getMethod("setBounds", android.graphics.Rect.class).invoke(wc, screenRect);
                wcCls.getMethod("setAppBounds", android.graphics.Rect.class).invoke(wc, screenRect);
                try {
                    // WindowConfiguration.WINDOWING_MODE_FREEFORM = 5, WINDOWING_MODE_FULLSCREEN = 1
                    int winMode = freeform ? 5 : 1;
                    wcCls.getMethod("setWindowingMode", int.class).invoke(wc, winMode);
                } catch (Throwable ignored) {
                    // Optional across Android API levels.
                }
                try {
                    int rotation = w > h ? android.view.Surface.ROTATION_90 : android.view.Surface.ROTATION_0;
                    wcCls.getMethod("setRotation", int.class).invoke(wc, rotation);
                } catch (Throwable ignored) {
                    // Optional across Android API levels.
                }
            }
        } catch (Throwable ignored) {
            // Optional across Android API levels.
        }
        return cfg;
    }

    public File filesDir() {
        File d = new File(dataDir, "files");
        d.mkdirs();
        return d;
    }

    public File cacheDir() {
        File d = new File(dataDir, "cache");
        d.mkdirs();
        return d;
    }

    public File codeCacheDir() {
        File d = new File(dataDir, "code_cache");
        d.mkdirs();
        return d;
    }

    public File databasesDir() {
        File d = new File(dataDir, "databases");
        d.mkdirs();
        return d;
    }

    public File noBackupFilesDir() {
        File d = new File(dataDir, "no_backup");
        d.mkdirs();
        return d;
    }

    public File externalFilesDir(String type) {
        File base = new File(containerDir, "ext_files");
        File d = (type != null && !type.isEmpty()) ? new File(base, type) : base;
        d.mkdirs();
        return d;
    }

    public File sharedStorageDir() {
        File d = new File(new File(new File(containerDir, "storage"), "emulated"), "0");
        d.mkdirs();
        return d;
    }

    public File sharedStorageDir(String subDir) {
        File base = sharedStorageDir();
        if (subDir == null || subDir.isEmpty()) {
            return base;
        }
        File d = new File(base, subDir);
        d.mkdirs();
        return d;
    }

    public File externalCacheDir() {
        File d = new File(containerDir, "ext_cache");
        d.mkdirs();
        return d;
    }

    public File obbDir() {
        File d = new File(containerDir, "obb");
        d.mkdirs();
        return d;
    }

    public File externalMediaDir() {
        File d = new File(sharedStorageDir("Android/media"), packageName);
        d.mkdirs();
        return d;
    }

    public File customDir(String name) {
        String safe = (name == null || name.isEmpty()) ? "default" : name.replace('/', '_');
        File d = new File(dataDir, "app_" + safe);
        d.mkdirs();
        return d;
    }

    public String guestNativeLibraryDir(String abi) {
        String arch = "arm64-v8a".equals(abi) ? "arm64" : abi;
        return "/data/app/" + packageName + "/lib/" + arch;
    }

    public File guestFilesDir() {
        File d = new File(guestDataDir, "files");
        d.mkdirs();
        return d;
    }

    public File guestCacheDir() {
        File d = new File(guestDataDir, "cache");
        d.mkdirs();
        return d;
    }

    public File guestDeviceProtectedDataDir() {
        guestDeviceProtectedDataDir.mkdirs();
        return guestDeviceProtectedDataDir;
    }

    public File guestSharedStorageDir() {
        guestSharedStorageDir.mkdirs();
        return guestSharedStorageDir;
    }

    public File guestSharedStorageDir(String subDir) {
        File base = guestSharedStorageDir();
        if (subDir == null || subDir.isEmpty()) {
            return base;
        }
        File d = new File(base, subDir);
        d.mkdirs();
        return d;
    }

    public File guestExternalFilesDir(String type) {
        File base = new File(guestSharedStorageDir, "Android/data/" + packageName + "/files");
        File d = (type != null && !type.isEmpty()) ? new File(base, type) : base;
        d.mkdirs();
        return d;
    }

    public File guestExternalCacheDir() {
        File d = new File(guestSharedStorageDir, "Android/data/" + packageName + "/cache");
        d.mkdirs();
        return d;
    }

    public File guestObbDir() {
        File d = new File(guestSharedStorageDir, "Android/obb/" + packageName);
        d.mkdirs();
        return d;
    }

    public File guestExternalMediaDir() {
        File d = new File(guestSharedStorageDir, "Android/media/" + packageName);
        d.mkdirs();
        return d;
    }
}
