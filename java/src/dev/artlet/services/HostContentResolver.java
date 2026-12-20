package dev.artlet.services;

import android.content.ContentProvider;
import android.content.ContentResolver;
import android.content.Context;
import android.content.IContentProvider;
import android.database.MatrixCursor;
import android.net.Uri;
import android.os.Bundle;

import java.lang.reflect.Method;
import java.util.Arrays;
import java.util.List;
import java.util.TreeMap;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.atomic.AtomicLong;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * In-process ContentResolver facade supporting:
 *   1. Built-in Android Settings (Global / System / Secure) key-value store for deterministic
 *      animation scales, font scale, and accessibility defaults without SettingsProvider IPC.
 *   2. Local ContentProvider authority routing for APK-declared providers.
 */
public final class HostContentResolver extends ContentResolver {
    private static final AtomicLong NEXT_ID = new AtomicLong();
    private static final class Setting {
        final long id = NEXT_ID.incrementAndGet();
        final String value;
        Setting(String value) { this.value = value; }
    }
    private static final ConcurrentHashMap<String, Setting> SETTINGS_GLOBAL = new ConcurrentHashMap<>();
    private static final ConcurrentHashMap<String, Setting> SETTINGS_SYSTEM = new ConcurrentHashMap<>();
    private static final ConcurrentHashMap<String, Setting> SETTINGS_SECURE = new ConcurrentHashMap<>();
    private static final ConcurrentHashMap<String, ContentProvider> LOCAL_PROVIDERS =
            new ConcurrentHashMap<>();

    static {
        // Deterministic defaults matching test/CI expectations (animations disabled unless overridden
        // via ARTLET_ANIMATOR_DURATION_SCALE, e.g. 1.0 for real RenderNodeAnimator / ripple tests).
        float animScale = parseValidScale(System.getenv("ARTLET_ANIMATOR_DURATION_SCALE"), 0.0f);
        SETTINGS_GLOBAL.put("animator_duration_scale", new Setting(Float.toString(animScale)));
        SETTINGS_GLOBAL.put("transition_animation_scale", new Setting("0.0"));
        SETTINGS_GLOBAL.put("window_animation_scale", new Setting("0.0"));
        SETTINGS_GLOBAL.put("development_settings_enabled", new Setting("1"));
        SETTINGS_SYSTEM.put("font_scale", new Setting("1.0"));
        SETTINGS_SYSTEM.put("screen_brightness", new Setting("128"));
        SETTINGS_SECURE.put("android_id", new Setting("artlet00000001"));
        SETTINGS_SECURE.put("accessibility_enabled", new Setting("0"));
    }

    public static float parseValidScale(String raw, float fallback) {
        if (raw == null) return fallback;
        String trimmed = raw.trim();
        if (trimmed.isEmpty()) return fallback;
        try {
            float v = Float.parseFloat(trimmed);
            if (!Float.isFinite(v) || v < 0.0f) return fallback;
            return v;
        } catch (NumberFormatException ignored) {
            return fallback;
        }
    }

    public static float getAnimatorDurationScale() {
        return parseValidScale(getSetting("global", "animator_duration_scale"), 0.0f);
    }

    private final IContentProvider mSettingsIContentProvider;
    private final IContentProvider mTelephonyProvider;

    public HostContentResolver(Context context) {
        super(context);
        mSettingsIContentProvider = createLocalSettingsProviderProxy();
        try {
            mTelephonyProvider = (IContentProvider) HostServiceRegistry.createLocalAidlInterface(
                    "android.content.IContentProvider", (proxy, method, args) -> {
                        if ("query".equals(method.getName()))
                            return HostTelephony.query((Uri) args[1], (String[]) args[2]);
                        return HostServiceRegistry.UNHANDLED;
                    });
        } catch (Exception e) {
            throw new IllegalStateException("Cannot install telephony provider", e);
        }
    }

    public static void registerLocalProvider(String authorities, ContentProvider provider) {
        if (authorities == null || provider == null) return;
        for (String auth : authorities.split(";")) {
            String trimmed = auth.trim();
            if (!trimmed.isEmpty()) {
                LOCAL_PROVIDERS.put(trimmed, provider);
            }
        }
    }

    public static ContentProvider getLocalProvider(String authority) {
        return authority != null ? LOCAL_PROVIDERS.get(authority) : null;
    }

    private static volatile HostMediaStoreProvider sMediaStoreProvider;
    private static volatile HostDownloadProvider sDownloadProvider;
    private static volatile HostDocumentsProvider sDocumentsProvider;

    public static synchronized void installBuiltinProviders(DeviceState state, Context appContext) {
        if (state == null || appContext == null) return;
        shutdownBuiltinProviders();

        HostMediaStoreProvider media = new HostMediaStoreProvider(state);
        attachBuiltin(media, appContext, state.packageName,
                HostMediaStoreProvider.AUTHORITY + ";" + HostMediaStoreProvider.AUTHORITY_LEGACY);
        registerLocalProvider(HostMediaStoreProvider.AUTHORITY, media);
        registerLocalProvider(HostMediaStoreProvider.AUTHORITY_LEGACY, media);
        sMediaStoreProvider = media;

        HostDownloadProvider downloads = new HostDownloadProvider(state, appContext);
        attachBuiltin(downloads, appContext, state.packageName, HostDownloadProvider.AUTHORITY);
        registerLocalProvider(HostDownloadProvider.AUTHORITY, downloads);
        sDownloadProvider = downloads;

        HostDocumentsProvider docs = new HostDocumentsProvider(state);
        attachBuiltin(docs, appContext, state.packageName, HostDocumentsProvider.AUTHORITY);
        registerLocalProvider(HostDocumentsProvider.AUTHORITY, docs);
        sDocumentsProvider = docs;
    }

    public static synchronized void shutdownBuiltinProviders() {
        HostDownloadProvider downloads = sDownloadProvider;
        sDownloadProvider = null;
        if (downloads != null) {
            LOCAL_PROVIDERS.remove(HostDownloadProvider.AUTHORITY, downloads);
            downloads.shutdown();
        }
        HostMediaStoreProvider media = sMediaStoreProvider;
        sMediaStoreProvider = null;
        if (media != null) {
            LOCAL_PROVIDERS.remove(HostMediaStoreProvider.AUTHORITY, media);
            LOCAL_PROVIDERS.remove(HostMediaStoreProvider.AUTHORITY_LEGACY, media);
            media.shutdown();
        }
        HostDocumentsProvider docs = sDocumentsProvider;
        sDocumentsProvider = null;
        if (docs != null) {
            LOCAL_PROVIDERS.remove(HostDocumentsProvider.AUTHORITY, docs);
            docs.shutdown();
        }
    }

    private static void attachBuiltin(ContentProvider provider,
                                      Context appContext,
                                      String packageName,
                                      String authority) {
        android.content.pm.ProviderInfo pi = new android.content.pm.ProviderInfo();
        pi.authority = authority;
        pi.packageName = packageName;
        pi.name = provider.getClass().getName();
        pi.exported = true;
        pi.grantUriPermissions = true;
        provider.attachInfo(appContext, pi);
    }

    public static void putSetting(String table, String key, String value) {
        ConcurrentHashMap<String, Setting> map = tableFor(table);
        Setting previous = value == null ? map.remove(key) : map.put(key, new Setting(value));
        if (!java.util.Objects.equals(previous == null ? null : previous.value, value)) {
            Uri uri = Uri.parse("content://settings").buildUpon().appendPath(table).appendPath(key).build();
            HostContentService.notifySettings(uri);
        }
    }

    public static String getSetting(String table, String key) {
        Setting setting = tableFor(table).get(key);
        return setting == null ? null : setting.value;
    }

    private static ConcurrentHashMap<String, Setting> tableFor(String table) {
        if ("global".equals(table)) return SETTINGS_GLOBAL;
        if ("secure".equals(table)) return SETTINGS_SECURE;
        if ("system".equals(table)) return SETTINGS_SYSTEM;
        throw new IllegalArgumentException("Unknown settings table");
    }

    private static final String[] COLUMNS = {"_id", "name", "value", "is_preserved_in_restore"};
    private static final Pattern NAME_EQUALS =
            Pattern.compile("name\\s*=\\s*(?:\\?|(['\"])([^'\"]*)\\1)");

    // SettingsProvider accepts item URIs or a single name equality, never arbitrary SQL.
    private static String selectedName(List<String> path, Bundle query) {
        String sql = query == null ? null : query.getString(QUERY_ARG_SQL_SELECTION);
        String[] args = query == null ? null : query.getStringArray(QUERY_ARG_SQL_SELECTION_ARGS);
        if (sql == null && args == null && path.size() == 2) return path.get(1);
        if (path.size() == 1) {
            if (sql == null && args == null) return null;
            if (sql != null) {
                sql = sql.trim();
                if (sql.startsWith("(") && sql.endsWith(")")) sql = sql.substring(1, sql.length() - 1).trim();
                Matcher m = NAME_EQUALS.matcher(sql);
                if (m.matches()) {
                    if (m.group(1) != null && args == null) return m.group(2);
                    if (m.group(1) == null && args != null && args.length == 1 && args[0] != null)
                        return args[0];
                }
            }
        }
        throw new IllegalArgumentException("Invalid Settings selection");
    }

    private static MatrixCursor querySettings(Uri uri, String[] projection, Bundle query) {
        if (!"content".equals(uri.getScheme()) || !"settings".equals(uri.getAuthority()))
            throw new HostServiceRegistry.AccessDenied("Only the current user's settings are available");
        List<String> path = uri.getPathSegments();
        String key = selectedName(path, query);
        ConcurrentHashMap<String, Setting> table = tableFor(path.get(0));
        String[] columns = (projection == null ? COLUMNS : projection).clone();
        for (String col : columns) {
            if (!Arrays.asList(COLUMNS).contains(col)) throw new IllegalArgumentException("Invalid Settings column");
        }
        MatrixCursor cursor = new MatrixCursor(columns);
        if (key == null) {
            new TreeMap<>(table).forEach((name, row) -> appendRow(cursor, name, row));
        } else {
            Setting row = table.get(key);
            if (row != null) appendRow(cursor, key, row);
        }
        return cursor;
    }

    private static void appendRow(MatrixCursor cursor, String name, Setting row) {
        MatrixCursor.RowBuilder values = cursor.newRow();
        for (String column : cursor.getColumnNames()) {
            switch (column) {
                case "_id": values.add(row.id); break;
                case "name": values.add(name); break;
                case "value": values.add(row.value); break;
                case "is_preserved_in_restore": values.add("false"); break;
            }
        }
    }

    private static IContentProvider createLocalSettingsProviderProxy() {
        try {
            return (IContentProvider) HostServiceRegistry.createLocalAidlInterface(
                    "android.content.IContentProvider",
                    (proxy, method, args) -> {
                        if ("query".equals(method.getName())) {
                            return querySettings((Uri) args[1], (String[]) args[2], (Bundle) args[3]);
                        }
                        if ("call".equals(method.getName()) && args != null) {
                            return handleSettingsCall(args);
                        }
                        return HostServiceRegistry.UNHANDLED;
                    });
        } catch (Exception e) {
            System.err.println("[Artlet][ContentResolver] Failed to build Settings provider proxy: " + e);
            return null;
        }
    }

    private static Bundle handleSettingsCall(Object[] args) {
        // IContentProvider.call(AttributionSource, authority, method, arg, extras)
        String method = (String) args[2];
        String key = (String) args[3];
        Bundle extras = (Bundle) args[4];
        Bundle result = new Bundle();
        if (method == null || key == null || (!method.startsWith("GET_") && !method.startsWith("PUT_")))
            return result;
        String table = method.substring(4);
        // Other namespaces, e.g. DeviceConfig, have their own protocol.
        if (!"system".equals(table) && !"global".equals(table) && !"secure".equals(table)) return result;
        int user = extras == null ? 0 : extras.getInt("_user", 0);
        if (user != 0 && user != -2) throw new HostServiceRegistry.AccessDenied("Cross-user settings access");
        if (method.startsWith("GET_")) {
            result.putString("value", getSetting(table, key));
        } else {
            if (!"system".equals(table)) throw new HostServiceRegistry.AccessDenied("WRITE_SECURE_SETTINGS required");
            putSetting(table, key, extras == null ? null : extras.getString("value"));
        }
        return result;
    }

    // Exact AOSP ContentResolver abstract methods invoked by Settings and query/call APIs.
    protected IContentProvider acquireProvider(Context c, String name) {
        IContentProvider provider = findProvider(name);
        TelemetryLog.lookup("ContentResolver.acquireProvider", name, provider);
        return provider;
    }

    private IContentProvider findProvider(String name) {
        if ("telephony".equals(name)) return mTelephonyProvider;
        if ("settings".equals(name)) {
            return mSettingsIContentProvider;
        }
        ContentProvider cp = LOCAL_PROVIDERS.get(name);
        if (cp != null) {
            try {
                Method m = ContentProvider.class.getMethod("getIContentProvider");
                return (IContentProvider) m.invoke(cp);
            } catch (Exception ignored) {
                return null;
            }
        }
        return null;
    }

    protected IContentProvider acquireExistingProvider(Context c, String name) {
        return acquireProvider(c, name);
    }

    protected IContentProvider acquireUnstableProvider(Context c, String name) {
        return acquireProvider(c, name);
    }

    public boolean releaseProvider(IContentProvider icp) {
        return true;
    }

    public boolean releaseUnstableProvider(IContentProvider icp) {
        return true;
    }

    public void unstableProviderDied(IContentProvider icp) {}
}
