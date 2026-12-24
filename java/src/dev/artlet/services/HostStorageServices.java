package dev.artlet.services;

import android.app.DownloadManager;
import android.app.usage.ExternalStorageStats;
import android.app.usage.StorageStats;
import android.app.usage.StorageStatsManager;
import android.content.Context;
import android.content.Intent;
import android.content.UriPermission;
import android.net.Uri;
import android.os.Looper;
import android.os.StatFs;
import android.os.UserHandle;
import android.os.storage.StorageManager;

import java.io.File;
import java.io.IOException;
import java.lang.reflect.Array;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.UUID;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CopyOnWriteArrayList;

import static dev.artlet.services.HostServiceRegistry.UNHANDLED;

/**
 * In-process Android storage, storage-stats, and persistable URI-grant services:
 *   - mount (IStorageManager) backing Context.STORAGE_SERVICE / StorageManager
 *   - storagestats (IStorageStatsManager) backing Context.STORAGE_STATS_SERVICE / StorageStatsManager
 *   - uri_grants (IUriGrantsManager) backing ContentResolver persistable URI permissions
 *   - Factory helpers for StorageManager, StorageStatsManager, and DownloadManager
 */
public final class HostStorageServices {
    private static final long MIN_CACHE_QUOTA_BYTES = 64L * 1024L * 1024L;
    private static final int PERSISTABLE_RW_MASK =
            Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_WRITE_URI_PERMISSION;

    private static final CopyOnWriteArrayList<Object> sStorageListeners = new CopyOnWriteArrayList<>();
    private static final ConcurrentHashMap<String, PersistedGrant> sPersistedGrants =
            new ConcurrentHashMap<>();
    private static volatile DeviceState sState;
    private static volatile HostSharedPreferences sGrantPrefs;

    private HostStorageServices() {}

    private static final class PersistedGrant {
        final Uri uri;
        int modeFlags;
        long persistedTime;

        PersistedGrant(Uri uri, int modeFlags, long persistedTime) {
            this.uri = uri;
            this.modeFlags = modeFlags;
            this.persistedTime = persistedTime;
        }
    }

    public static void install(DeviceState state) throws Exception {
        sState = state;
        sStorageListeners.clear();
        sPersistedGrants.clear();
        sGrantPrefs = new HostSharedPreferences(new File(state.hostSystemDir(), "uri-grants.xml"));
        loadPersistedGrants();

        HostServiceRegistry.registerLocalAidlService(
                "mount", "android.os.storage.IStorageManager", HostStorageServices::handleStorageManager);
        HostServiceRegistry.registerLocalAidlService(
                Context.STORAGE_STATS_SERVICE,
                "android.app.usage.IStorageStatsManager",
                HostStorageServices::handleStorageStats);
        HostServiceRegistry.registerLocalAidlService(
                "uri_grants", "android.app.IUriGrantsManager", HostStorageServices::handleUriGrants);
    }

    public static void clear() {
        sStorageListeners.clear();
        sPersistedGrants.clear();
        sGrantPrefs = null;
        sState = null;
    }

    // ---- Manager factories for HostContext ----

    public static StorageManager createStorageManager(Context context, Looper mainLooper) {
        try {
            Constructor<StorageManager> ctor =
                    StorageManager.class.getDeclaredConstructor(Context.class, Looper.class);
            ctor.setAccessible(true);
            return ctor.newInstance(context, mainLooper);
        } catch (Throwable t) {
            System.err.println("[Artlet][Storage] StorageManager init failed: " + t);
            return null;
        }
    }

    public static StorageStatsManager createStorageStatsManager(Context context) {
        return HostServiceRegistry.createManager(
                context,
                Context.STORAGE_STATS_SERVICE,
                StorageStatsManager.class,
                "android.app.usage.IStorageStatsManager");
    }

    public static DownloadManager createDownloadManager(Context context) {
        try {
            Constructor<DownloadManager> ctor =
                    DownloadManager.class.getDeclaredConstructor(Context.class);
            ctor.setAccessible(true);
            return ctor.newInstance(context);
        } catch (Throwable t) {
            System.err.println("[Artlet][Storage] DownloadManager init failed: " + t);
            return null;
        }
    }

    // ---- IStorageManager ----

    private static Object handleStorageManager(Object proxy, Method method, Object[] args) throws Exception {
        DeviceState state = sState;
        if (state == null) return UNHANDLED;
        String name = method.getName();
        switch (name) {
            case "getVolumeList": {
                File root = state.guestSharedStorageDir();
                Class<?> volumeCls = method.getReturnType().getComponentType();
                Object primary = createStorageVolume(volumeCls, root);
                Object result = Array.newInstance(volumeCls, 1);
                Array.set(result, 0, primary);
                return result;
            }
            case "getVolumes": {
                Class<?> volInfoCls = method.getReturnType().getComponentType();
                Object vol = createPrimaryVolumeInfo(volInfoCls, state.guestSharedStorageDir());
                Object result = Array.newInstance(volInfoCls, vol != null ? 1 : 0);
                if (vol != null) {
                    Array.set(result, 0, vol);
                }
                return result;
            }
            case "getVolumeRecords":
            case "getDisks": {
                Class<?> comp = method.getReturnType().getComponentType();
                return comp != null ? Array.newInstance(comp, 0) : null;
            }
            case "getPrimaryStorageUuid":
                // AOSP convention: null maps to StorageManager.UUID_DEFAULT.
                return null;
            case "getInternalStorageBlockDeviceSize":
                return totalBytes(state.dataDir);
            case "getAllocatableBytes":
                return availableBytes(state.dataDir);
            case "allocateBytes": {
                long requested = (args != null && args.length >= 2 && args[1] instanceof Long)
                        ? (Long) args[1] : 0L;
                long avail = availableBytes(state.dataDir);
                if (requested < 0 || requested > avail) {
                    throw new IOException("Insufficient storage space: requested=" + requested
                            + " available=" + avail);
                }
                return null;
            }
            case "getCacheQuotaBytes":
                return cacheQuotaBytes(state);
            case "getCacheSizeBytes":
                return appCacheBytes(state);
            case "mkdirs": {
                String path = (args != null && args.length >= 2 && args[1] instanceof String)
                        ? (String) args[1] : null;
                if (path != null && !path.isEmpty()) {
                    File target = new File(path);
                    String canonicalTarget = target.getCanonicalPath();
                    File[] allowedRoots = new File[]{
                            state.guestDataDir,
                            state.guestDeviceProtectedDataDir,
                            state.guestSharedStorageDir,
                            state.guestExternalFilesDir(null),
                            state.guestExternalCacheDir(),
                            state.guestObbDir(),
                            state.dataDir,
                            state.deviceProtectedDataDir(),
                            state.sharedStorageDir(),
                            state.externalFilesDir(null),
                            state.externalCacheDir(),
                            state.obbDir()
                    };
                    for (File root : allowedRoots) {
                        String canonicalRoot = root.getCanonicalPath();
                        if (canonicalTarget.equals(canonicalRoot)
                                || canonicalTarget.startsWith(canonicalRoot + File.separator)) {
                            target.mkdirs();
                            break;
                        }
                    }
                }
                return 0;
            }
            case "getExternalStorageMountMode":
                return 1; // StorageManager.MOUNT_MODE_EXTERNAL_DEFAULT
            case "registerListener":
                if (args != null && args.length > 0 && args[0] != null) {
                    sStorageListeners.addIfAbsent(args[0]);
                }
                return null;
            case "unregisterListener":
                if (args != null && args.length > 0 && args[0] != null) {
                    sStorageListeners.remove(args[0]);
                }
                return null;
            case "isEncrypted":
            case "supportsCheckpoint":
            case "isAppIoBlocked":
                return Boolean.FALSE;
            case "fixupAppDir":
            case "notifyAppIoBlocked":
            case "notifyAppIoResumed":
                return null;
            case "getCloudMediaProvider":
                return null;
            case "getInternalStorageRemainingLifetime":
                return -1;
            default:
                return UNHANDLED;
        }
    }

    private static Object createStorageVolume(Class<?> volumeCls, File root) throws Exception {
        Constructor<?> ctor = volumeCls.getDeclaredConstructor(
                String.class, File.class, File.class, String.class,
                boolean.class, boolean.class, boolean.class, boolean.class, boolean.class,
                long.class, UserHandle.class, UUID.class, String.class, String.class);
        ctor.setAccessible(true);
        return ctor.newInstance(
                "emulated;0",
                root,
                root,
                "Internal storage",
                true,   // primary
                false,  // removable
                true,   // emulated
                false,  // allowMassStorage
                false,  // externallyManaged
                0L,     // maxFileSize
                android.os.Process.myUserHandle(),
                StorageManager.UUID_DEFAULT,
                null,   // fsUuid (null for primary emulated volume)
                root.isDirectory() ? "mounted" : "unmounted");
    }

    private static Object createPrimaryVolumeInfo(Class<?> volInfoCls, File root) {
        try {
            Class<?> diskCls = Class.forName("android.os.storage.DiskInfo");
            Constructor<?> ctor = volInfoCls.getDeclaredConstructor(
                    String.class, int.class, diskCls, String.class);
            ctor.setAccessible(true);
            int typeEmulated = volInfoCls.getField("TYPE_EMULATED").getInt(null);
            int stateMounted = volInfoCls.getField("STATE_MOUNTED").getInt(null);
            Object info = ctor.newInstance("emulated;0", typeEmulated, null, null);
            volInfoCls.getField("state").setInt(info, stateMounted);
            volInfoCls.getField("mountUserId").setInt(info, 0);
            try {
                int primary = volInfoCls.getField("MOUNT_FLAG_PRIMARY").getInt(null);
                int visible = volInfoCls.getField("MOUNT_FLAG_VISIBLE").getInt(null);
                volInfoCls.getField("mountFlags").setInt(info, primary | visible);
            } catch (Throwable ignored) {
                // Optional across API levels.
            }
            String p = root.getAbsolutePath();
            volInfoCls.getField("path").set(info, p);
            volInfoCls.getField("internalPath").set(info, p);
            return info;
        } catch (Throwable t) {
            System.err.println("[Artlet][Storage] VolumeInfo build warning: " + t);
            return null;
        }
    }

    // ---- IStorageStatsManager ----

    private static Object handleStorageStats(Object proxy, Method method, Object[] args) throws Exception {
        DeviceState state = sState;
        if (state == null) return UNHANDLED;
        String name = method.getName();
        switch (name) {
            case "isQuotaSupported":
                return Boolean.TRUE;
            case "isReservedSupported":
                return Boolean.FALSE;
            case "getTotalBytes":
                return totalBytes(state.dataDir);
            case "getFreeBytes":
                return availableBytes(state.dataDir);
            case "getCacheBytes":
                return appCacheBytes(state);
            case "getCacheQuotaBytes":
                return cacheQuotaBytes(state);
            case "queryStatsForPackage":
            case "queryStatsForUid":
            case "queryStatsForUser":
            case "queryArtManagedStats":
                return buildStorageStats(state);
            case "queryExternalStatsForUser":
                return buildExternalStorageStats(state);
            case "queryCratesForPackage":
            case "queryCratesForUid":
            case "queryCratesForUser":
                return wrapParceledList(Collections.emptyList());
            default:
                return UNHANDLED;
        }
    }

    private static StorageStats buildStorageStats(DeviceState state) throws Exception {
        Constructor<StorageStats> ctor = StorageStats.class.getDeclaredConstructor();
        ctor.setAccessible(true);
        StorageStats stats = ctor.newInstance();
        long apkBytes = 0L;
        if (state.apkPath != null && !state.apkPath.isEmpty()) {
            File apk = new File(state.apkPath);
            if (apk.isFile()) {
                apkBytes = apk.length();
            }
        }
        long internalCache = dirSizeBytes(state.cacheDir()) + dirSizeBytes(state.codeCacheDir());
        long externalCache = dirSizeBytes(state.externalCacheDir());
        long totalData = dirSizeBytes(state.dataDir);
        long nonCacheData = Math.max(0L, totalData - internalCache - externalCache);

        setFieldIfPresent(stats, "packageName", state.packageName);
        setFieldIfPresent(stats, "userHandle", 0);
        setFieldIfPresent(stats, "uid", state.logicalUid);
        setFieldIfPresent(stats, "apkBytes", apkBytes);
        setFieldIfPresent(stats, "codeBytes", apkBytes);
        setFieldIfPresent(stats, "dataBytes", nonCacheData);
        setFieldIfPresent(stats, "cacheBytes", internalCache + externalCache);
        setFieldIfPresent(stats, "externalCacheBytes", externalCache);
        return stats;
    }

    private static ExternalStorageStats buildExternalStorageStats(DeviceState state) throws Exception {
        Constructor<ExternalStorageStats> ctor = ExternalStorageStats.class.getDeclaredConstructor();
        ctor.setAccessible(true);
        ExternalStorageStats stats = ctor.newInstance();
        long[] buckets = new long[4]; // [total, image, video, audio]
        scanExternalDir(state.sharedStorageDir(), buckets);
        long appBytes = dirSizeBytes(state.externalFilesDir(null)) + dirSizeBytes(state.externalCacheDir());
        long obbBytes = dirSizeBytes(state.obbDir());
        setFieldIfPresent(stats, "totalBytes", buckets[0] + appBytes + obbBytes);
        setFieldIfPresent(stats, "imageBytes", buckets[1]);
        setFieldIfPresent(stats, "videoBytes", buckets[2]);
        setFieldIfPresent(stats, "audioBytes", buckets[3]);
        setFieldIfPresent(stats, "appBytes", appBytes);
        setFieldIfPresent(stats, "obbBytes", obbBytes);
        return stats;
    }

    private static void scanExternalDir(File dir, long[] buckets) {
        if (dir == null || !dir.isDirectory()) return;
        File[] children = dir.listFiles();
        if (children == null) return;
        for (File f : children) {
            if (f.isDirectory()) {
                scanExternalDir(f, buckets);
            } else if (f.isFile()) {
                long len = f.length();
                buckets[0] += len;
                String lower = f.getName().toLowerCase(Locale.ROOT);
                if (lower.endsWith(".jpg") || lower.endsWith(".jpeg") || lower.endsWith(".png")
                        || lower.endsWith(".webp") || lower.endsWith(".gif") || lower.endsWith(".bmp")
                        || lower.endsWith(".heic") || lower.endsWith(".svg")) {
                    buckets[1] += len;
                } else if (lower.endsWith(".mp4") || lower.endsWith(".mkv") || lower.endsWith(".webm")
                        || lower.endsWith(".mov") || lower.endsWith(".avi")) {
                    buckets[2] += len;
                } else if (lower.endsWith(".mp3") || lower.endsWith(".wav") || lower.endsWith(".ogg")
                        || lower.endsWith(".flac") || lower.endsWith(".m4a") || lower.endsWith(".aac")) {
                    buckets[3] += len;
                }
            }
        }
    }

    // ---- IUriGrantsManager ----

    private static Object handleUriGrants(Object proxy, Method method, Object[] args) throws Exception {
        String name = method.getName();
        switch (name) {
            case "takePersistableUriPermission": {
                Uri uri = (args != null && args.length >= 1 && args[0] instanceof Uri) ? (Uri) args[0] : null;
                int flags = (args != null && args.length >= 2 && args[1] instanceof Integer)
                        ? ((Integer) args[1]) & PERSISTABLE_RW_MASK : 0;
                if (uri != null && flags != 0) {
                    String key = uri.toString();
                    long now = System.currentTimeMillis();
                    sPersistedGrants.compute(key, (k, existing) -> {
                        if (existing == null) {
                            return new PersistedGrant(uri, flags, now);
                        }
                        existing.modeFlags |= flags;
                        existing.persistedTime = now;
                        return existing;
                    });
                    savePersistedGrants();
                }
                return null;
            }
            case "releasePersistableUriPermission": {
                Uri uri = (args != null && args.length >= 1 && args[0] instanceof Uri) ? (Uri) args[0] : null;
                int flags = (args != null && args.length >= 2 && args[1] instanceof Integer)
                        ? ((Integer) args[1]) & PERSISTABLE_RW_MASK : 0;
                if (uri != null && flags != 0) {
                    String key = uri.toString();
                    sPersistedGrants.computeIfPresent(key, (k, existing) -> {
                        existing.modeFlags &= ~flags;
                        return existing.modeFlags == 0 ? null : existing;
                    });
                    savePersistedGrants();
                }
                return null;
            }
            case "getUriPermissions": {
                boolean incoming = (args != null && args.length >= 2 && args[1] instanceof Boolean)
                        ? (Boolean) args[1] : true;
                if (!incoming) {
                    return wrapParceledList(Collections.emptyList());
                }
                List<UriPermission> list = new ArrayList<>();
                Constructor<UriPermission> ctor = UriPermission.class.getDeclaredConstructor(
                        Uri.class, int.class, long.class);
                ctor.setAccessible(true);
                for (PersistedGrant g : sPersistedGrants.values()) {
                    list.add(ctor.newInstance(g.uri, g.modeFlags, g.persistedTime));
                }
                return wrapParceledList(list);
            }
            case "getGrantedUriPermissions":
                return wrapParceledList(Collections.emptyList());
            case "clearGrantedUriPermissions":
                sPersistedGrants.clear();
                savePersistedGrants();
                return null;
            case "grantUriPermissionFromOwner":
                return null;
            case "checkGrantUriPermission_ignoreNonSystem":
                return sState != null ? sState.logicalUid : 10000;
            default:
                return UNHANDLED;
        }
    }

    private static void loadPersistedGrants() {
        HostSharedPreferences prefs = sGrantPrefs;
        if (prefs == null) return;
        Map<String, ?> all = prefs.getAll();
        for (Map.Entry<String, ?> entry : all.entrySet()) {
            if (!(entry.getValue() instanceof String)) continue;
            String val = (String) entry.getValue();
            int sep = val.indexOf('|');
            if (sep <= 0) continue;
            try {
                int flags = Integer.parseInt(val.substring(0, sep));
                long time = Long.parseLong(val.substring(sep + 1));
                Uri uri = Uri.parse(entry.getKey());
                if (flags != 0) {
                    sPersistedGrants.put(entry.getKey(), new PersistedGrant(uri, flags, time));
                }
            } catch (NumberFormatException ignored) {
                // Skip malformed persisted entry.
            }
        }
    }

    private static void savePersistedGrants() {
        HostSharedPreferences prefs = sGrantPrefs;
        if (prefs == null) return;
        android.content.SharedPreferences.Editor ed = prefs.edit().clear();
        for (Map.Entry<String, PersistedGrant> e : sPersistedGrants.entrySet()) {
            PersistedGrant g = e.getValue();
            ed.putString(e.getKey(), g.modeFlags + "|" + g.persistedTime);
        }
        ed.commit();
    }

    // ---- Disk helpers ----

    public static long totalBytes(File dir) {
        try {
            return new StatFs(dir.getAbsolutePath()).getTotalBytes();
        } catch (Throwable ignored) {
            return 32L * 1024L * 1024L * 1024L;
        }
    }

    public static long availableBytes(File dir) {
        try {
            return new StatFs(dir.getAbsolutePath()).getAvailableBytes();
        } catch (Throwable ignored) {
            return 16L * 1024L * 1024L * 1024L;
        }
    }

    private static long appCacheBytes(DeviceState state) {
        return dirSizeBytes(state.cacheDir())
                + dirSizeBytes(state.codeCacheDir())
                + dirSizeBytes(state.externalCacheDir());
    }

    private static long cacheQuotaBytes(DeviceState state) {
        return Math.max(MIN_CACHE_QUOTA_BYTES, availableBytes(state.dataDir) / 10L);
    }

    public static long dirSizeBytes(File dir) {
        if (dir == null || !dir.exists()) return 0L;
        if (dir.isFile()) return dir.length();
        long sum = 0L;
        File[] files = dir.listFiles();
        if (files == null) return 0L;
        for (File f : files) {
            sum += f.isDirectory() ? dirSizeBytes(f) : f.length();
        }
        return sum;
    }

    private static Object wrapParceledList(List<?> items) {
        try {
            Class<?> sliceCls = Class.forName("android.content.pm.ParceledListSlice");
            Constructor<?> ctor = sliceCls.getConstructor(List.class);
            return ctor.newInstance(items);
        } catch (Throwable t) {
            return null;
        }
    }

    private static void setFieldIfPresent(Object target, String name, Object val) {
        try {
            Field f = target.getClass().getField(name);
            f.setAccessible(true);
            f.set(target, val);
        } catch (Throwable ignored) {
            // Optional across API levels.
        }
    }
}
