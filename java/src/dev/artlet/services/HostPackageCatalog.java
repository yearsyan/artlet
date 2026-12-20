package dev.artlet.services;

import android.content.ComponentName;
import android.content.pm.ApplicationInfo;
import android.content.pm.ComponentInfo;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.pm.PermissionGroupInfo;
import android.content.pm.PermissionInfo;
import android.content.pm.PackageManager.NameNotFoundException;
import android.content.res.AssetManager;
import android.content.res.Resources;
import android.os.Parcel;

import com.android.internal.pm.parsing.PackageInfoCommonUtils;
import com.android.internal.pm.parsing.PackageParser2;
import com.android.internal.pm.parsing.PackageParserException;
import com.android.internal.pm.pkg.component.ParsedPermissionGroup;
import com.android.internal.pm.pkg.component.ParsedComponent;
import com.android.server.pm.pkg.AndroidPackage;

import java.io.File;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.Comparator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;

/**
 * A single-user catalog of stand-alone APKs. Only the primary APK has an app
 * context and a class loader. Archives must stay in place until process exit.
 */
final class HostPackageCatalog {
    // ParsingPackageUtils.PARSE_COLLECT_CERTIFICATES in the pinned Android 17 framework.
    private static final int COLLECT_CERTIFICATES = 1 << 5;
    private static final long SIGNING = PackageManager.GET_SIGNATURES
            | PackageManager.GET_SIGNING_CERTIFICATES;
    private static final long DIRECT_BOOT = PackageManager.MATCH_DIRECT_BOOT_AWARE
            | PackageManager.MATCH_DIRECT_BOOT_UNAWARE;

    private final PackageParser2.Callback callback;
    private final DeviceState state;
    private final Resources primary;
    private final Map<String, Entry> packages = new LinkedHashMap<>();
    private Permissions permissions;
    private final Map<ComponentName, Integer> componentStates = new ConcurrentHashMap<>();
    private volatile int appState = PackageManager.COMPONENT_ENABLED_STATE_DEFAULT;

    PackageManager.Property property(String key, String name, String className)
            throws NameNotFoundException {
        Entry entry = packages.get(name);
        if (entry == null) throw new NameNotFoundException(name);
        AndroidPackage pkg = entry.parsed;
        if (className == null) {
            PackageManager.Property value = pkg.getProperties().get(key);
            if (value != null) return value;
        } else {
            for (List<? extends ParsedComponent> group : Arrays.asList(
                    pkg.getActivities(), pkg.getProviders(), pkg.getReceivers(), pkg.getServices())) {
                for (ParsedComponent component : group) {
                    if (!className.equals(component.getName())) continue;
                    PackageManager.Property value = component.getProperties().get(key);
                    if (value != null) return value;
                }
            }
        }
        throw new NameNotFoundException(key);
    }

    List<AndroidPackage> manifests() {
        List<AndroidPackage> result = new ArrayList<>(packages.size());
        for (Entry entry : packages.values()) result.add(entry.parsed);
        return result;
    }

    // Load platform permission declarations only on demand. framework-res.apk is not
    // a launchable catalog entry and should never change the installed package count.
    synchronized Permissions permissions() {
        if (permissions != null) return permissions;
        Permissions result = new Permissions();
        String root = System.getProperty("artlet.runtime_pack", "");
        File framework = new File(root, "framework/framework-res.apk");
        if (!root.isEmpty() && framework.isFile()) {
            try {
                result.add(parse(framework, 0));
            } catch (PackageParserException | RuntimeException e) {
                System.err.println("[Artlet] Could not read platform permissions: " + e);
            }
        }
        for (AndroidPackage pkg : manifests()) result.add(pkg);
        return permissions = result;
    }

    static final class Permissions {
        final Map<String, PermissionInfo> declarations = new LinkedHashMap<>();
        final Map<String, PermissionGroupInfo> groups = new LinkedHashMap<>();

        private void add(AndroidPackage pkg) {
            PackageInfo info = PackageInfoCommonUtils.generate(pkg,
                    PackageManager.GET_PERMISSIONS | PackageManager.GET_META_DATA, 0);
            if (info != null && info.permissions != null) {
                for (PermissionInfo p : info.permissions) declarations.putIfAbsent(p.name, p);
            }
            for (ParsedPermissionGroup group : pkg.getPermissionGroups()) {
                PermissionGroupInfo g = new PermissionGroupInfo();
                g.packageName = pkg.getPackageName();
                g.name = group.getName();
                g.flags = group.getFlags();
                g.labelRes = group.getLabelRes();
                g.nonLocalizedLabel = group.getNonLocalizedLabel();
                g.descriptionRes = group.getDescriptionRes();
                g.icon = group.getIcon();
                g.priority = group.getPriority();
                g.metaData = group.getMetaData();
                groups.putIfAbsent(g.name, g);
            }
        }
    }

    int componentState(ComponentName name) {
        return componentStates.getOrDefault(name, PackageManager.COMPONENT_ENABLED_STATE_DEFAULT);
    }

    void setComponentState(ComponentName name, int value) {
        if (!state.packageName.equals(name.getPackageName())) throw new SecurityException(name.toString());
        if (value < 0 || value > PackageManager.COMPONENT_ENABLED_STATE_DISABLED) {
            throw new IllegalArgumentException("Invalid component state " + value);
        }
        if (value == PackageManager.COMPONENT_ENABLED_STATE_DEFAULT) componentStates.remove(name);
        else componentStates.put(name, value);
    }

    int appState(String name) {
        return state.packageName.equals(name) ? appState : PackageManager.COMPONENT_ENABLED_STATE_DEFAULT;
    }

    void setAppState(String name, int value) {
        if (!state.packageName.equals(name)) throw new SecurityException(name);
        if (value < 0 || value > PackageManager.COMPONENT_ENABLED_STATE_DISABLED_UNTIL_USED) {
            throw new IllegalArgumentException("Invalid application state " + value);
        }
        appState = value;
    }

    HostPackageCatalog(PackageManager parser, DeviceState state, Resources primary) {
        // Match PackageManager.getPackageArchiveInfo, but keep the finalized
        // package so the framework can generate different flag projections.
        callback = new PackageParser2.Callback() {
            @Override public boolean hasFeature(String feature) {
                return parser.hasSystemFeature(feature);
            }
            @Override public Set<String> getHiddenApiWhitelistedApps() {
                return Collections.emptySet();
            }
            @Override public Set<String> getInstallConstraintsAllowlist() {
                return Collections.emptySet();
            }
            @Override public boolean isChangeEnabled(long id, ApplicationInfo app) {
                return false;
            }
        };
        this.state = state;
        this.primary = primary;
        File primaryFile = new File(state.apkPath).getAbsoluteFile();
        add(primaryFile, state.logicalUid, true);

        String directory = System.getProperty("artlet.packages_dir", "");
        if (directory.isEmpty()) return;
        File[] files = new File(directory).listFiles(f ->
                f.getName().toLowerCase(Locale.ROOT).endsWith(".apk")
                && Files.isRegularFile(f.toPath(), LinkOption.NOFOLLOW_LINKS));
        if (files == null) throw new IllegalArgumentException("Cannot read APK directory " + directory);
        Arrays.sort(files, Comparator.comparing(File::getName));
        int uid = 10000;
        for (File file : files) {
            // The primary APK may also be in the supplied catalog directory.
            if (file.getAbsoluteFile().equals(primaryFile)) continue;
            if (uid == state.logicalUid) uid++;
            if (uid > 19999) throw new IllegalArgumentException("No free application UIDs");
            if (add(file, uid, false)) uid++;
        }
    }

    private AndroidPackage parse(File file, int flags) throws PackageParserException {
        try (PackageParser2 parser = new PackageParser2(null, null, null, callback)) {
            return parser.parsePackage(file, flags, false).hideAsFinal();
        }
    }

    private boolean add(File file, int uid, boolean current) {
        String path = file.getAbsolutePath();
        AndroidPackage info;
        try {
            info = parse(file, 0);
            if (info == null || info.getPackageName() == null) {
                throw new IllegalArgumentException("invalid package metadata");
            }
        } catch (PackageParserException | RuntimeException e) {
            if (current) throw new IllegalArgumentException("Cannot parse primary APK " + path, e);
            System.err.println("[Artlet] Skipping APK " + path + ": " + e);
            return false;
        }
        if (current && !state.packageName.equals(info.getPackageName())) {
            throw new IllegalArgumentException("Inconsistent primary APK package name");
        }
        if (!current && "android".equals(info.getPackageName())) {
            System.err.println("[Artlet] Skipping reserved platform package in " + path);
            return false;
        }
        if (packages.containsKey(info.getPackageName())) {
            System.err.println("[Artlet] Skipping duplicate " + info.getPackageName() + " in " + path);
            return false;
        }
        packages.put(info.getPackageName(), new Entry(info, path, uid, file.lastModified()));
        return true;
    }

    PackageInfo get(String name, long flags) throws NameNotFoundException {
        Entry entry = packages.get(name);
        if (entry == null || (flags & PackageManager.MATCH_SYSTEM_ONLY) != 0) {
            throw new NameNotFoundException(name);
        }
        return entry.read(flags);
    }

    List<PackageInfo> all(long flags) {
        List<PackageInfo> result = new ArrayList<>(packages.size());
        if ((flags & PackageManager.MATCH_SYSTEM_ONLY) != 0) return result;
        for (Entry entry : packages.values()) {
            try {
                result.add(entry.read(flags));
            } catch (NameNotFoundException e) {
                System.err.println("[Artlet] APK no longer readable: " + entry.path);
            }
        }
        return result;
    }

    String nameForUid(int uid) {
        for (Entry e : packages.values()) if (e.uid == uid) return e.name;
        return null;
    }

    Resources resources(String name) throws NameNotFoundException {
        if (state.packageName.equals(name)) return primary;
        if ("android".equals(name)) return Resources.getSystem();
        Entry entry = packages.get(name);
        if (entry == null) throw new NameNotFoundException(name);
        return entry.resources();
    }

    private final class Entry {
        final String name;
        final String path;
        final int uid;
        final long timestamp;
        private Resources resources;
        private volatile AndroidPackage parsed;
        private final Object signingLock = new Object();
        private boolean checkedSigning;
        private boolean hasSigning;

        Entry(AndroidPackage parsed, String path, int uid, long timestamp) {
            this.parsed = parsed;
            this.name = parsed.getPackageName();
            this.path = path;
            this.uid = uid;
            this.timestamp = timestamp;
        }

        private boolean ensureSigning() throws NameNotFoundException {
            // Only signing callers need to wait for certificate collection. Ordinary
            // queries can use the original manifest until the signed one is published.
            synchronized (signingLock) {
                if (checkedSigning) return hasSigning;
                try {
                    AndroidPackage signed = parse(new File(path), COLLECT_CERTIFICATES);
                    if (!name.equals(signed.getPackageName())) throw new NameNotFoundException(name);
                    parsed = signed;
                    hasSigning = true;
                } catch (PackageParserException unsigned) {
                    // Keep unsigned fixtures queryable without supplying a signer.
                }
                checkedSigning = true;
                return hasSigning;
            }
        }

        PackageInfo read(long flags) throws NameNotFoundException {
            if ((flags & SIGNING) != 0 && !ensureSigning()) flags &= ~SIGNING;
            return project(flags);
        }

        private synchronized PackageInfo project(long flags) throws NameNotFoundException {
            if ((flags & DIRECT_BOOT) == 0) flags |= DIRECT_BOOT;
            PackageInfo source = PackageInfoCommonUtils.generate(parsed, flags, 0);
            if (source == null) throw new NameNotFoundException(name);
            // Some generated fields alias the parsed package. Preserve Binder's
            // isolation for nested Bundles, arrays and component information.
            Parcel parcel = Parcel.obtain();
            try {
                source.writeToParcel(parcel, 0);
                parcel.setDataPosition(0);
                PackageInfo info = PackageInfo.CREATOR.createFromParcel(parcel);
                ApplicationInfo app = info.applicationInfo;
                app.sourceDir = app.publicSourceDir = path;
                app.uid = uid;
                if (name.equals(state.packageName) && info.requestedPermissionsFlags != null) {
                    // Match the primary app's existing host permission policy. Catalog
                    // apps only supply metadata and have no runtime grants.
                    for (int i = 0; i < info.requestedPermissionsFlags.length; i++) {
                        info.requestedPermissionsFlags[i] |= PackageInfo.REQUESTED_PERMISSION_GRANTED;
                    }
                }
                int enabled = appState(name);
                if (enabled != PackageManager.COMPONENT_ENABLED_STATE_DEFAULT) {
                    app.enabled = enabled == PackageManager.COMPONENT_ENABLED_STATE_ENABLED;
                }
                if ((flags & PackageManager.GET_META_DATA) == 0) app.metaData = null;
                app.flags |= ApplicationInfo.FLAG_INSTALLED;
                app.dataDir = name.equals(state.packageName) ? state.dataDir.getAbsolutePath() : null;
                app.deviceProtectedDataDir = name.equals(state.packageName)
                        ? state.deviceProtectedDataDir().getAbsolutePath() : null;
                String abi = android.os.Build.SUPPORTED_64_BIT_ABIS.length > 0
                        ? android.os.Build.SUPPORTED_64_BIT_ABIS[0]
                        : "x86_64";
                if (app.nativeLibraryDir == null || app.nativeLibraryDir.isEmpty()) {
                    app.nativeLibraryDir = name.equals(state.packageName)
                            ? new File(new File(state.hostCodeDir(), "lib"), abi).getAbsolutePath()
                            : (path + "!/lib/" + abi);
                }
                try {
                    java.lang.reflect.Field abiField = ApplicationInfo.class.getField("primaryCpuAbi");
                    if (abiField.get(app) == null) {
                        abiField.set(app, abi);
                    }
                } catch (Throwable ignored) {
                    // Hidden framework field on some API levels.
                }
                info.firstInstallTime = info.lastUpdateTime = timestamp;
                link(info.activities, app);
                link(info.receivers, app);
                link(info.providers, app);
                link(info.services, app);
                return info;
            } finally {
                parcel.recycle();
            }
        }

        synchronized Resources resources() throws NameNotFoundException {
            if (resources != null) {
                if (!resources.getConfiguration().getLocales().equals(primary.getConfiguration().getLocales())) {
                    resources.updateConfiguration(primary.getConfiguration(), primary.getDisplayMetrics());
                }
                return resources;
            }
            try {
                AssetManager assets = AssetManager.class.getConstructor().newInstance();
                int cookie = (Integer) AssetManager.class.getMethod("addAssetPath", String.class)
                        .invoke(assets, path);
                if (cookie == 0) {
                    assets.close();
                    throw new NameNotFoundException(path);
                }
                resources = new Resources(assets, primary.getDisplayMetrics(), primary.getConfiguration());
                return resources;
            } catch (ReflectiveOperationException e) {
                throw new NameNotFoundException("Cannot load resources for " + name + ": " + e);
            }
        }
    }

    private void link(ComponentInfo[] components, ApplicationInfo app) {
        if (components != null) {
            for (ComponentInfo component : components) {
                component.applicationInfo = app;
                if (componentStates.isEmpty()) continue;
                int enabled = componentState(new ComponentName(component.packageName, component.name));
                if (enabled != PackageManager.COMPONENT_ENABLED_STATE_DEFAULT) {
                    component.enabled = enabled == PackageManager.COMPONENT_ENABLED_STATE_ENABLED;
                }
            }
        }
    }
}
