package dev.artlet.services;

import android.content.ComponentName;
import android.content.pm.ActivityInfo;
import android.content.pm.ApplicationInfo;
import android.content.pm.ComponentInfo;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.pm.PermissionGroupInfo;
import android.content.pm.PermissionInfo;
import android.content.pm.ProviderInfo;
import android.content.pm.ServiceInfo;
import android.content.pm.Signature;
import android.content.pm.SigningInfo;
import android.content.pm.PackageManager.NameNotFoundException;
import android.content.res.AssetManager;
import android.content.res.Resources;
import android.os.Parcel;
import android.os.Parcelable;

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
        File framework = new File("/system/framework/framework-res.apk");
        if (!framework.isFile()) {
            String root = System.getProperty("artlet.runtime_pack", "");
            if (!root.isEmpty()) framework = new File(root, "framework/framework-res.apk");
        }
        if (framework.isFile()) {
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
        File hostPrimaryFile = new File(state.apkPath).getAbsoluteFile();
        File guestPrimaryFile = new File(state.guestApkPath);
        add(guestPrimaryFile.isFile() ? guestPrimaryFile : hostPrimaryFile, state.logicalUid, true);
        int uid = 10000;
        if (SystemWebView.configured()) {
            if (uid == state.logicalUid) uid++;
            if (add(SystemWebView.ARCHIVE, uid, false)) uid++;
        }

        String directory = System.getProperty("artlet.packages_dir", "");
        if (directory.isEmpty()) return;
        File[] files = new File(directory).listFiles(f ->
                f.getName().toLowerCase(Locale.ROOT).endsWith(".apk")
                && Files.isRegularFile(f.toPath(), LinkOption.NOFOLLOW_LINKS));
        if (files == null) throw new IllegalArgumentException("Cannot read APK directory " + directory);
        Arrays.sort(files, Comparator.comparing(File::getName));
        for (File file : files) {
            // The primary APK may also be in the supplied catalog directory.
            if (file.getAbsoluteFile().equals(hostPrimaryFile)) continue;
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
        if (entry == null || !entry.matches(flags)) {
            throw new NameNotFoundException(name);
        }
        return entry.read(flags);
    }

    ActivityInfo getActivityInfo(ComponentName component, int flags) throws NameNotFoundException {
        return getComponent(component, PackageManager.GET_ACTIVITIES, ActivityInfo.CREATOR, flags);
    }

    ActivityInfo getReceiverInfo(ComponentName component, int flags) throws NameNotFoundException {
        return getComponent(component, PackageManager.GET_RECEIVERS, ActivityInfo.CREATOR, flags);
    }

    ServiceInfo getServiceInfo(ComponentName component, int flags) throws NameNotFoundException {
        return getComponent(component, PackageManager.GET_SERVICES, ServiceInfo.CREATOR, flags);
    }

    ProviderInfo getProviderInfo(ComponentName component, int flags) throws NameNotFoundException {
        return getComponent(component, PackageManager.GET_PROVIDERS, ProviderInfo.CREATOR, flags);
    }

    private <T extends ComponentInfo> T getComponent(ComponentName component,
                                                     long kindFlag,
                                                     Parcelable.Creator<T> creator,
                                                     int flags) throws NameNotFoundException {
        Entry entry = packages.get(component.getPackageName());
        if (entry == null || !entry.matches(flags)) {
            throw new NameNotFoundException(component.toString());
        }
        return entry.readComponent(component, kindFlag, creator, flags);
    }

    List<PackageInfo> all(long flags) {
        List<PackageInfo> result = new ArrayList<>(packages.size());
        for (Entry entry : packages.values()) {
            if (!entry.matches(flags)) continue;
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
        private SigningInfo cachedSigningInfo;
        private Signature[] cachedLegacySignatures;
        private Map<String, ActivityInfo> activityIndex;
        private Map<String, ActivityInfo> receiverIndex;
        private Map<String, ServiceInfo> serviceIndex;
        private Map<String, ProviderInfo> providerIndex;

        Entry(AndroidPackage parsed, String path, int uid, long timestamp) {
            this.parsed = parsed;
            this.name = parsed.getPackageName();
            this.path = path;
            this.uid = uid;
            this.timestamp = timestamp;
        }

        private boolean collectSigningFast() {
            try {
                Class<?> verifierCls = Class.forName("android.util.apk.ApkSignatureVerifier");
                Class<?> parseInputCls = Class.forName("android.content.pm.parsing.result.ParseInput");
                Class<?> parseTypeCls = Class.forName("android.content.pm.parsing.result.ParseTypeImpl");
                Class<?> parseResultCls = Class.forName("android.content.pm.parsing.result.ParseResult");
                Class<?> signingDetailsCls = Class.forName("android.content.pm.SigningDetails");

                int targetSdk = 1;
                try {
                    Object sdk = parsed.getClass().getMethod("getTargetSdkVersion").invoke(parsed);
                    if (sdk instanceof Integer) targetSdk = (Integer) sdk;
                } catch (ReflectiveOperationException ignored) {
                }
                int minScheme = (Integer) verifierCls
                        .getMethod("getMinimumSignatureSchemeVersionForTargetSdk", int.class)
                        .invoke(null, targetSdk);
                Object input = parseTypeCls.getMethod("forParsingWithoutPlatformCompat").invoke(null);
                Object result = verifierCls
                        .getMethod("unsafeGetCertsWithoutVerification", parseInputCls, String.class, int.class)
                        .invoke(null, input, path, minScheme);
                boolean ok = Boolean.TRUE.equals(parseResultCls.getMethod("isSuccess").invoke(result));
                if (!ok) {
                    // Unsigned or malformed archive: matches PackageParserException path.
                    hasSigning = false;
                    return true;
                }
                Object details = parseResultCls.getMethod("getResult").invoke(result);
                if (details == null) {
                    hasSigning = false;
                    return true;
                }
                boolean hasSigs = Boolean.TRUE.equals(signingDetailsCls.getMethod("hasSignatures").invoke(details));
                if (!hasSigs) {
                    hasSigning = false;
                    return true;
                }
                Signature[] sigs = (Signature[]) signingDetailsCls.getMethod("getSignatures").invoke(details);
                boolean hasPast = Boolean.TRUE.equals(
                        signingDetailsCls.getMethod("hasPastSigningCertificates").invoke(details));
                if (hasPast) {
                    Signature[] past = (Signature[]) signingDetailsCls
                            .getMethod("getPastSigningCertificates").invoke(details);
                    if (past != null && past.length > 0) {
                        cachedLegacySignatures = new Signature[]{past[0]};
                    }
                }
                if (cachedLegacySignatures == null && sigs != null && sigs.length > 0) {
                    cachedLegacySignatures = sigs.clone();
                }
                cachedSigningInfo = SigningInfo.class.getConstructor(signingDetailsCls).newInstance(details);
                hasSigning = true;
                return true;
            } catch (ReflectiveOperationException | LinkageError e) {
                return false;
            }
        }

        private boolean ensureSigning() throws NameNotFoundException {
            // Only signing callers need to wait for certificate collection. Ordinary
            // queries can use the original manifest until signing metadata is cached.
            synchronized (signingLock) {
                if (checkedSigning) return hasSigning;
                if (collectSigningFast()) {
                    checkedSigning = true;
                    return hasSigning;
                }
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

        private boolean systemProvider() {
            return SystemWebView.configured() && path.equals(SystemWebView.ARCHIVE.getAbsolutePath());
        }

        boolean matches(long flags) {
            return (flags & PackageManager.MATCH_SYSTEM_ONLY) == 0 || systemProvider();
        }

        private void configureAppInfo(ApplicationInfo app, long flags) {
            app.sourceDir = app.publicSourceDir = path;
            app.uid = uid;
            int enabled = appState(name);
            if (enabled != PackageManager.COMPONENT_ENABLED_STATE_DEFAULT) {
                app.enabled = enabled == PackageManager.COMPONENT_ENABLED_STATE_ENABLED;
            }
            if ((flags & PackageManager.GET_META_DATA) == 0) app.metaData = null;
            app.flags |= ApplicationInfo.FLAG_INSTALLED;
            if (systemProvider()) app.flags |= ApplicationInfo.FLAG_SYSTEM;
            app.dataDir = name.equals(state.packageName) ? state.guestDataDir.getAbsolutePath() : null;
            app.deviceProtectedDataDir = name.equals(state.packageName)
                    ? state.guestDeviceProtectedDataDir().getAbsolutePath() : null;
            String abi = android.os.Build.SUPPORTED_64_BIT_ABIS.length > 0
                    ? android.os.Build.SUPPORTED_64_BIT_ABIS[0]
                    : "x86_64";
            if (app.nativeLibraryDir == null || app.nativeLibraryDir.isEmpty()) {
                app.nativeLibraryDir = name.equals(state.packageName)
                        ? state.guestNativeLibraryDir(abi)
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
        }

        @SuppressWarnings("unchecked")
        private synchronized <T extends ComponentInfo> Map<String, T> componentIndex(long kindFlag) {
            if (kindFlag == PackageManager.GET_ACTIVITIES && activityIndex != null) {
                return (Map<String, T>) activityIndex;
            }
            if (kindFlag == PackageManager.GET_RECEIVERS && receiverIndex != null) {
                return (Map<String, T>) receiverIndex;
            }
            if (kindFlag == PackageManager.GET_SERVICES && serviceIndex != null) {
                return (Map<String, T>) serviceIndex;
            }
            if (kindFlag == PackageManager.GET_PROVIDERS && providerIndex != null) {
                return (Map<String, T>) providerIndex;
            }
            long queryFlags = kindFlag | PackageManager.GET_META_DATA
                    | PackageManager.MATCH_DISABLED_COMPONENTS | DIRECT_BOOT;
            PackageInfo full = PackageInfoCommonUtils.generate(parsed, queryFlags, 0);
            Map<String, ComponentInfo> map = new LinkedHashMap<>();
            ComponentInfo[] arr = null;
            if (full != null) {
                if (kindFlag == PackageManager.GET_ACTIVITIES) arr = full.activities;
                else if (kindFlag == PackageManager.GET_RECEIVERS) arr = full.receivers;
                else if (kindFlag == PackageManager.GET_SERVICES) arr = full.services;
                else if (kindFlag == PackageManager.GET_PROVIDERS) arr = full.providers;
            }
            if (arr != null) {
                for (ComponentInfo c : arr) {
                    if (c != null && c.name != null) {
                        if (c.applicationInfo == null) c.applicationInfo = full.applicationInfo;
                        map.put(c.name, c);
                    }
                }
            }
            if (kindFlag == PackageManager.GET_ACTIVITIES) activityIndex = (Map<String, ActivityInfo>) (Map<?, ?>) map;
            else if (kindFlag == PackageManager.GET_RECEIVERS) receiverIndex = (Map<String, ActivityInfo>) (Map<?, ?>) map;
            else if (kindFlag == PackageManager.GET_SERVICES) serviceIndex = (Map<String, ServiceInfo>) (Map<?, ?>) map;
            else if (kindFlag == PackageManager.GET_PROVIDERS) providerIndex = (Map<String, ProviderInfo>) (Map<?, ?>) map;
            return (Map<String, T>) map;
        }

        private synchronized <T extends ComponentInfo> T readComponent(ComponentName component,
                                                                       long kindFlag,
                                                                       Parcelable.Creator<T> creator,
                                                                       int flags) throws NameNotFoundException {
            Map<String, T> index = componentIndex(kindFlag);
            T source = index.get(component.getClassName());
            if (source == null) throw new NameNotFoundException(component.toString());
            Parcel parcel = Parcel.obtain();
            try {
                source.writeToParcel(parcel, 0);
                parcel.setDataPosition(0);
                T clone = creator.createFromParcel(parcel);
                if (clone.applicationInfo != null) {
                    configureAppInfo(clone.applicationInfo, flags);
                }
                if ((flags & PackageManager.GET_META_DATA) == 0) {
                    clone.metaData = null;
                }
                int override = componentState(component);
                if (override != PackageManager.COMPONENT_ENABLED_STATE_DEFAULT) {
                    clone.enabled = override == PackageManager.COMPONENT_ENABLED_STATE_ENABLED;
                }
                if (!HostIntentResolver.enabled(clone, flags)) {
                    throw new NameNotFoundException(component.toString());
                }
                return clone;
            } finally {
                parcel.recycle();
            }
        }

        private synchronized PackageInfo project(long flags) throws NameNotFoundException {
            if ((flags & DIRECT_BOOT) == 0) flags |= DIRECT_BOOT;
            long genFlags = (cachedSigningInfo != null) ? (flags & ~SIGNING) : flags;
            PackageInfo source = PackageInfoCommonUtils.generate(parsed, genFlags, 0);
            if (source == null) throw new NameNotFoundException(name);
            // Some generated fields alias the parsed package. Preserve Binder's
            // isolation for nested Bundles, arrays and component information.
            Parcel parcel = Parcel.obtain();
            try {
                source.writeToParcel(parcel, 0);
                parcel.setDataPosition(0);
                PackageInfo info = PackageInfo.CREATOR.createFromParcel(parcel);
                ApplicationInfo app = info.applicationInfo;
                if (name.equals(state.packageName) && info.requestedPermissionsFlags != null) {
                    // Match the primary app's existing host permission policy. Catalog
                    // apps only supply metadata and have no runtime grants.
                    for (int i = 0; i < info.requestedPermissionsFlags.length; i++) {
                        info.requestedPermissionsFlags[i] |= PackageInfo.REQUESTED_PERMISSION_GRANTED;
                    }
                }
                configureAppInfo(app, flags);
                if (cachedSigningInfo != null) {
                    if ((flags & PackageManager.GET_SIGNING_CERTIFICATES) != 0) {
                        info.signingInfo = new SigningInfo(cachedSigningInfo);
                    }
                    if ((flags & PackageManager.GET_SIGNATURES) != 0 && cachedLegacySignatures != null) {
                        Signature[] copy = new Signature[cachedLegacySignatures.length];
                        for (int i = 0; i < copy.length; i++) {
                            copy[i] = new Signature(cachedLegacySignatures[i].toByteArray());
                        }
                        info.signatures = copy;
                    }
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
