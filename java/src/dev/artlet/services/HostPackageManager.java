package dev.artlet.services;

import android.app.PendingIntent;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.IntentSender;
import android.content.pm.ActivityInfo;
import android.content.pm.ApplicationInfo;
import android.content.pm.ChangedPackages;
import android.content.pm.ComponentInfo;
import android.content.pm.FeatureInfo;
import android.content.pm.InstallSourceInfo;
import android.content.pm.InstrumentationInfo;
import android.content.pm.ModuleInfo;
import android.content.pm.PackageItemInfo;
import android.content.pm.PackageInfo;
import android.content.pm.PackageInstaller;
import android.content.pm.PackageManager;
import android.content.pm.PermissionGroupInfo;
import android.content.pm.PermissionInfo;
import android.content.pm.ProviderInfo;
import android.content.pm.ResolveInfo;
import android.content.pm.ServiceInfo;
import android.content.pm.SharedLibraryInfo;
import android.content.pm.Signature;
import android.content.pm.SigningInfo;
import android.content.pm.VersionedPackage;
import android.content.res.Resources;
import android.content.res.XmlResourceParser;
import android.graphics.Rect;
import android.graphics.drawable.Drawable;
import android.os.Parcel;
import android.os.Parcelable;
import android.os.UserHandle;

import dev.artlet.bootstrap.NativeBridge;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashSet;
import java.util.List;
import java.util.Objects;

/**
 * Package metadata and resources are visible across the catalog. Only the primary APK executes.
 */
public final class HostPackageManager extends PackageManager {
    private final DeviceState mState;
    private final HostPackageCatalog mCatalog;
    private final HostIntentResolver mResolver;
    private final Context mContext;
    private PackageInstaller mInstaller;

    public HostPackageManager(DeviceState state, Resources resources, Context context) {
        mContext = context;
        mState = state;
        mCatalog = new HostPackageCatalog(this, state, resources);
        mResolver = new HostIntentResolver(mCatalog, state.packageName);
    }

    @Override public Property getProperty(String key, String packageName) throws NameNotFoundException {
        return mCatalog.property(Objects.requireNonNull(key), Objects.requireNonNull(packageName), null);
    }

    @Override public Property getProperty(String key, ComponentName component) throws NameNotFoundException {
        return mCatalog.property(Objects.requireNonNull(key), component.getPackageName(), component.getClassName());
    }

    @Override
    public boolean hasSystemFeature(String name) {
        return hasSystemFeature(name, 0);
    }

    private static final class Vulkan {
        private static final int[] FEATURES = NativeBridge.nativeVulkanFeatures();
        static final int VERSION = FEATURES == null ? 0 : FEATURES[0];
        static final int LEVEL = FEATURES == null ? -1 : FEATURES[1];
    }

    @Override
    public boolean hasSystemFeature(String name, int version) {
        if (FEATURE_WEBVIEW.equals(name) && SystemWebView.configured()) return version <= 0;
        if (FEATURE_VULKAN_HARDWARE_VERSION.equals(name))
            return Vulkan.LEVEL >= 0 && version <= Vulkan.VERSION;
        if (FEATURE_VULKAN_HARDWARE_LEVEL.equals(name))
            return Vulkan.LEVEL >= 0 && version <= Vulkan.LEVEL;
        if (version > 0 || name == null) return false;
        if (FEATURE_TOUCHSCREEN.equals(name) || FEATURE_FAKETOUCH.equals(name)) {
            return true;
        }
        VirtualDeviceConfig.Snapshot snap = VirtualDeviceConfig.get();
        if (FEATURE_USB_HOST.equals(name)) return snap.usbHostSupported;
        if (FEATURE_WIFI.equals(name) || FEATURE_WIFI_DIRECT.equals(name)) {
            return snap.wifi.supported;
        }
        if (FEATURE_LOCATION.equals(name)
                || FEATURE_LOCATION_GPS.equals(name)
                || FEATURE_LOCATION_NETWORK.equals(name)) {
            return snap.location.supported;
        }
        if (FEATURE_BLUETOOTH.equals(name)) {
            return snap.bluetooth.supported;
        }
        if (FEATURE_BLUETOOTH_LE.equals(name)) {
            return snap.bluetooth.supported && snap.bluetooth.bleSupported;
        }
        if (FEATURE_CAMERA_ANY.equals(name)) {
            return snap.cameras.hasAny();
        }
        if (FEATURE_CAMERA.equals(name)) {
            return snap.cameras.hasBack();
        }
        if (FEATURE_CAMERA_FRONT.equals(name)) {
            return snap.cameras.hasFront();
        }
        if (FEATURE_CAMERA_AUTOFOCUS.equals(name)) {
            return snap.cameras.hasBack();
        }
        return false;
    }

    @Override
    public ApplicationInfo getApplicationInfo(String packageName, int flags) throws NameNotFoundException {
        return getApplicationInfo(packageName, ApplicationInfoFlags.of(Integer.toUnsignedLong(flags)));
    }

    @Override
    public PackageInfo getPackageInfo(String packageName, int flags) throws NameNotFoundException {
        return mCatalog.get(packageName, Integer.toUnsignedLong(flags));
    }

    @Override
    public PackageInfo getPackageInfo(String packageName, PackageInfoFlags flags) throws NameNotFoundException {
        return mCatalog.get(packageName, flags.getValue());
    }

    @Override
    public PackageInfo getPackageInfo(VersionedPackage versionedPackage, int flags) throws NameNotFoundException {
        return getPackageInfo(versionedPackage, PackageInfoFlags.of(Integer.toUnsignedLong(flags)));
    }

    @Override
    public PackageInfo getPackageInfo(VersionedPackage version, PackageInfoFlags flags)
            throws NameNotFoundException {
        PackageInfo info = getPackageInfo(version.getPackageName(), flags);
        if (version.getLongVersionCode() != -1 && info.getLongVersionCode() != version.getLongVersionCode()) {
            throw new NameNotFoundException(version.toString());
        }
        return info;
    }

    @Override
    public ApplicationInfo getApplicationInfo(String name, ApplicationInfoFlags flags)
            throws NameNotFoundException {
        if ("android".equals(name)) {
            ApplicationInfo system = new ApplicationInfo();
            system.packageName = name;
            system.uid = 1000;
            system.flags = ApplicationInfo.FLAG_SYSTEM | ApplicationInfo.FLAG_INSTALLED;
            return system;
        }
        return mCatalog.get(name, flags.getValue()).applicationInfo;
    }

    @Override
    public Resources getResourcesForApplication(ApplicationInfo app) throws NameNotFoundException {
        return mCatalog.resources(app.packageName);
    }

    @Override
    public Resources getResourcesForApplication(String name) throws NameNotFoundException {
        return mCatalog.resources(name);
    }

    @Override
    public Resources getResourcesForActivity(ComponentName name) throws NameNotFoundException {
        return getResourcesForApplication(getActivityInfo(name, 0).applicationInfo);
    }

    @Override
    public CharSequence getApplicationLabel(ApplicationInfo info) {
        return info.loadLabel(this);
    }

    @Override
    public ActivityInfo getActivityInfo(ComponentName component, int flags) throws NameNotFoundException {
        return mCatalog.getActivityInfo(component, flags);
    }

    @Override
    public ActivityInfo getActivityInfo(ComponentName component, ComponentInfoFlags flags) throws NameNotFoundException {
        return getActivityInfo(component, (int) flags.getValue());
    }

    @Override
    public InstallSourceInfo getInstallSourceInfo(String name) throws NameNotFoundException {
        mCatalog.get(name, 0);
        try {
            return InstallSourceInfo.class.getConstructor(String.class, SigningInfo.class, String.class,
                    String.class, String.class, int.class).newInstance(null, null, null, null, null,
                            PackageInstaller.PACKAGE_SOURCE_LOCAL_FILE);
        } catch (ReflectiveOperationException e) {
            throw new IllegalStateException("Cannot construct InstallSourceInfo", e);
        }
    }

    @Override
    public int checkPermission(String permName, String pkgName) {
        TelemetryLog.record(TelemetryLog.Tier.PARTIAL, "PackageManager", "checkPermission");
        // The running app retains its host permission policy. Catalog APKs
        // have no runtime permission grants or executable identity.
        return mState.packageName.equals(pkgName) ? applicationPermission(permName) : PERMISSION_DENIED;
    }

    /** Signature-only operations are never available to the running APK. */
    public static int applicationPermission(String permission) {
        if (permission == null) return PERMISSION_DENIED;
        switch (permission) {
            case "android.permission.WRITE_SECURE_SETTINGS":
            case "android.permission.INTERACT_ACROSS_USERS":
            case "android.permission.INTERACT_ACROSS_USERS_FULL":
            case "android.permission.READ_PRIVILEGED_PHONE_STATE":
            case "android.permission.READ_DEVICE_IDENTIFIERS":
            case "android.permission.MODIFY_PHONE_STATE":
            case "android.permission.WRITE_APN_SETTINGS":
            case "android.permission.MANAGE_USB":
            case "android.permission.BATTERY_STATS":
            case "android.permission.NETWORK_STACK":
            case "android.permission.NETWORK_SETTINGS":
            case "android.permission.OBSERVE_NETWORK_POLICY":
            case "android.permission.PACKAGE_USAGE_STATS":
            case "android.permission.DUMP":
                return PERMISSION_DENIED;
            default: return PERMISSION_GRANTED;
        }
    }

    @Override public String[] currentToCanonicalPackageNames(String[] names) { return names; }
    @Override public String[] canonicalToCurrentPackageNames(String[] names) { return names; }
    @Override public Intent getLaunchIntentForPackage(String name) {
        Intent front = launch(name, Intent.CATEGORY_INFO);
        return front != null ? front : launch(name, Intent.CATEGORY_LAUNCHER);
    }
    @Override public IntentSender getLaunchIntentSenderForPackage(String name) {
        Objects.requireNonNull(name);
        Intent intent = getLaunchIntentForPackage(name);
        if (intent == null) {
            // Android surfaces resolution failures at send time.
            intent = new Intent(Intent.ACTION_MAIN).addCategory(Intent.CATEGORY_LAUNCHER).setPackage(name);
        }
        return PendingIntent.getActivity(mContext, 0, intent, PendingIntent.FLAG_IMMUTABLE).getIntentSender();
    }
    @Override public Intent getLeanbackLaunchIntentForPackage(String name) {
        return launch(name, Intent.CATEGORY_LEANBACK_LAUNCHER);
    }
    private Intent launch(String name, String category) {
        if (name == null) return null;
        Intent intent = new Intent(Intent.ACTION_MAIN).addCategory(category).setPackage(name);
        ResolveInfo first = resolveActivity(intent, 0);
        return first == null ? null : intent.setClassName(name, first.activityInfo.name)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
    }
    @Override public int[] getPackageGids(String packageName) { return new int[0]; }
    @Override public int[] getPackageGids(String packageName, int flags) { return new int[0]; }
    @Override public int[] getPackageGids(String packageName, PackageInfoFlags flags) { return new int[0]; }
    @Override public int getPackageUid(String name, int flags) throws NameNotFoundException {
        return getApplicationInfo(name, flags).uid;
    }
    @Override public int getPackageUid(String name, PackageInfoFlags flags) throws NameNotFoundException {
        return getApplicationInfo(name, ApplicationInfoFlags.of(flags.getValue())).uid;
    }
    private static <T extends PackageItemInfo> T project(T source, Parcelable.Creator<T> creator, int flags) {
        Parcel parcel = Parcel.obtain();
        try {
            source.writeToParcel(parcel, 0);
            parcel.setDataPosition(0);
            T result = creator.createFromParcel(parcel);
            if ((flags & GET_META_DATA) == 0) result.metaData = null;
            return result;
        } finally {
            parcel.recycle();
        }
    }
    @Override public PermissionInfo getPermissionInfo(String name, int flags) throws NameNotFoundException {
        TelemetryLog.record(TelemetryLog.Tier.HANDLED, "PackageManager", "getPermissionInfo");
        PermissionInfo p = mCatalog.permissions().declarations.get(name);
        if (p == null) throw new NameNotFoundException(name);
        return project(p, PermissionInfo.CREATOR, flags);
    }
    @Override public List<PermissionInfo> queryPermissionsByGroup(String group, int flags)
            throws NameNotFoundException {
        TelemetryLog.record(TelemetryLog.Tier.HANDLED, "PackageManager", "queryPermissionsByGroup");
        HostPackageCatalog.Permissions all = mCatalog.permissions();
        if (group != null && !all.groups.containsKey(group)) throw new NameNotFoundException(group);
        List<PermissionInfo> result = new ArrayList<>();
        for (PermissionInfo p : all.declarations.values()) {
            if (Objects.equals(group, p.group)) result.add(project(p, PermissionInfo.CREATOR, flags));
        }
        return result;
    }
    @Override public PermissionGroupInfo getPermissionGroupInfo(String name, int flags) throws NameNotFoundException {
        PermissionGroupInfo g = mCatalog.permissions().groups.get(name);
        if (g == null) throw new NameNotFoundException(name);
        return project(g, PermissionGroupInfo.CREATOR, flags);
    }
    @Override public List<PermissionGroupInfo> getAllPermissionGroups(int flags) {
        TelemetryLog.record(TelemetryLog.Tier.HANDLED, "PackageManager", "getAllPermissionGroups");
        List<PermissionGroupInfo> result = new ArrayList<>();
        for (PermissionGroupInfo g : mCatalog.permissions().groups.values()) {
            result.add(project(g, PermissionGroupInfo.CREATOR, flags));
        }
        return result;
    }
    @Override public ActivityInfo getReceiverInfo(ComponentName component, int flags) throws NameNotFoundException {
        return mCatalog.getReceiverInfo(component, flags);
    }
    @Override public ActivityInfo getReceiverInfo(ComponentName component, ComponentInfoFlags flags)
            throws NameNotFoundException {
        return getReceiverInfo(component, (int) flags.getValue());
    }
    @Override public ServiceInfo getServiceInfo(ComponentName component, int flags) throws NameNotFoundException {
        return mCatalog.getServiceInfo(component, flags);
    }
    @Override public ServiceInfo getServiceInfo(ComponentName component, ComponentInfoFlags flags)
            throws NameNotFoundException {
        return getServiceInfo(component, (int) flags.getValue());
    }
    @Override public ProviderInfo getProviderInfo(ComponentName component, int flags) throws NameNotFoundException {
        return mCatalog.getProviderInfo(component, flags);
    }
    @Override public ProviderInfo getProviderInfo(ComponentName component, ComponentInfoFlags flags)
            throws NameNotFoundException {
        return getProviderInfo(component, (int) flags.getValue());
    }
    @Override public List<ModuleInfo> getInstalledModules(int flags) { return Collections.emptyList(); }
    @Override public List<PackageInfo> getInstalledPackages(int flags) {
        return mCatalog.all(Integer.toUnsignedLong(flags));
    }
    @Override public List<PackageInfo> getInstalledPackages(PackageInfoFlags flags) {
        return mCatalog.all(flags.getValue());
    }
    @Override public List<PackageInfo> getPackagesHoldingPermissions(String[] permissions, int flags) {
        return getPackagesHoldingPermissions(permissions, PackageInfoFlags.of(Integer.toUnsignedLong(flags)));
    }
    @Override public List<PackageInfo> getPackagesHoldingPermissions(String[] permissions, PackageInfoFlags flags) {
        TelemetryLog.record(TelemetryLog.Tier.PARTIAL, "PackageManager", "getPackagesHoldingPermissions");
        List<PackageInfo> result = new ArrayList<>();
        HashSet<String> wanted = new HashSet<>(Arrays.asList(permissions));
        if (wanted.isEmpty()) return result;
        for (PackageInfo p : mCatalog.all(flags.getValue() | GET_PERMISSIONS)) {
            if (p.requestedPermissions == null) continue;
            List<String> held = new ArrayList<>();
            for (int i = 0; i < p.requestedPermissions.length; ++i) {
                if (wanted.contains(p.requestedPermissions[i])
                        && (p.requestedPermissionsFlags[i] & PackageInfo.REQUESTED_PERMISSION_GRANTED) != 0) {
                    held.add(p.requestedPermissions[i]);
                }
            }
            if (held.isEmpty()) continue;
            if ((flags.getValue() & GET_PERMISSIONS) == 0) {
                p.permissions = null;
                p.requestedPermissions = held.toArray(new String[0]);
                p.requestedPermissionsFlags = null;
            }
            result.add(p);
        }
        return result;
    }
    @Override public boolean isPermissionRevokedByPolicy(String permName, String pkgName) { return false; }
    @Override public boolean addPermission(PermissionInfo info) { return false; }
    @Override public boolean addPermissionAsync(PermissionInfo info) { return false; }
    @Override public void removePermission(String name) {}
    @Override public int checkSignatures(String first, String second) {
        try {
            Signature[] a = getPackageInfo(first, GET_SIGNATURES).signatures;
            Signature[] b = getPackageInfo(second, GET_SIGNATURES).signatures;
            if (a == null || a.length == 0) {
                return b == null || b.length == 0 ? SIGNATURE_NEITHER_SIGNED : SIGNATURE_FIRST_NOT_SIGNED;
            }
            if (b == null || b.length == 0) return SIGNATURE_SECOND_NOT_SIGNED;
            return new HashSet<>(Arrays.asList(a)).equals(new HashSet<>(Arrays.asList(b)))
                    ? SIGNATURE_MATCH : SIGNATURE_NO_MATCH;
        } catch (NameNotFoundException e) {
            return SIGNATURE_UNKNOWN_PACKAGE;
        }
    }
    @Override public int checkSignatures(int first, int second) {
        return checkSignatures(getNameForUid(first), getNameForUid(second));
    }
    @Override public String[] getPackagesForUid(int uid) {
        String name = getNameForUid(uid);
        return name == null ? null : new String[]{name};
    }
    @Override public String getNameForUid(int uid) { return mCatalog.nameForUid(uid); }
    @Override public List<ApplicationInfo> getInstalledApplications(int flags) {
        return getInstalledApplications(ApplicationInfoFlags.of(Integer.toUnsignedLong(flags)));
    }
    @Override public List<ApplicationInfo> getInstalledApplications(ApplicationInfoFlags flags) {
        List<ApplicationInfo> result = new ArrayList<>();
        for (PackageInfo info : mCatalog.all(flags.getValue())) result.add(info.applicationInfo);
        return result;
    }
    @Override public boolean isInstantApp() { return false; }
    @Override public boolean isInstantApp(String packageName) { return false; }
    @Override public int getInstantAppCookieMaxBytes() { return 0; }
    @Override public byte[] getInstantAppCookie() { return new byte[0]; }
    @Override public void clearInstantAppCookie() {}
    @Override public void updateInstantAppCookie(byte[] cookie) {}
    @Override public String[] getSystemSharedLibraryNames() { return new String[0]; }
    @Override public List<SharedLibraryInfo> getSharedLibraries(int flags) {
        TelemetryLog.record(TelemetryLog.Tier.STUB_DEFAULT, "PackageManager", "getSharedLibraries");
        return Collections.emptyList();
    }
    @Override public List<SharedLibraryInfo> getSharedLibraries(PackageInfoFlags flags) {
        TelemetryLog.record(TelemetryLog.Tier.STUB_DEFAULT, "PackageManager", "getSharedLibraries");
        return Collections.emptyList();
    }
    @Override public ChangedPackages getChangedPackages(int sequenceNumber) { return null; }
    @Override public FeatureInfo[] getSystemAvailableFeatures() {
        TelemetryLog.record(TelemetryLog.Tier.HANDLED, "PackageManager", "getSystemAvailableFeatures");
        List<FeatureInfo> features = new ArrayList<>();
        addFeature(features, FEATURE_TOUCHSCREEN);
        addFeature(features, FEATURE_FAKETOUCH);
        if (SystemWebView.configured()) addFeature(features, FEATURE_WEBVIEW);
        if (Vulkan.LEVEL >= 0) {
            addFeature(features, FEATURE_VULKAN_HARDWARE_VERSION, Vulkan.VERSION);
            addFeature(features, FEATURE_VULKAN_HARDWARE_LEVEL, Vulkan.LEVEL);
        }
        VirtualDeviceConfig.Snapshot snap = VirtualDeviceConfig.get();
        if (snap.usbHostSupported) addFeature(features, FEATURE_USB_HOST);
        if (snap.wifi.supported) {
            addFeature(features, FEATURE_WIFI);
            addFeature(features, FEATURE_WIFI_DIRECT);
        }
        if (snap.location.supported) {
            addFeature(features, FEATURE_LOCATION);
            addFeature(features, FEATURE_LOCATION_GPS);
            addFeature(features, FEATURE_LOCATION_NETWORK);
        }
        if (snap.bluetooth.supported) {
            addFeature(features, FEATURE_BLUETOOTH);
            if (snap.bluetooth.bleSupported) {
                addFeature(features, FEATURE_BLUETOOTH_LE);
            }
        }
        if (snap.cameras.hasAny()) {
            addFeature(features, FEATURE_CAMERA_ANY);
        }
        if (snap.cameras.hasBack()) {
            addFeature(features, FEATURE_CAMERA);
            addFeature(features, FEATURE_CAMERA_AUTOFOCUS);
        }
        if (snap.cameras.hasFront()) {
            addFeature(features, FEATURE_CAMERA_FRONT);
        }
        return features.toArray(new FeatureInfo[0]);
    }

    private static void addFeature(List<FeatureInfo> out, String name) {
        addFeature(out, name, 0);
    }

    private static void addFeature(List<FeatureInfo> out, String name, int version) {
        FeatureInfo info = new FeatureInfo();
        info.name = name;
        info.version = version;
        out.add(info);
    }
    // Dispatch must never choose a catalog APK, even if it has a higher priority filter.
    private Intent local(Intent intent) {
        Intent target = intent.getComponent() == null && intent.getSelector() != null
                ? intent.getSelector() : intent;
        String pkg = target.getComponent() == null ? target.getPackage() : target.getComponent().getPackageName();
        if (pkg != null && !pkg.equals(mState.packageName)) return null;
        return pkg == null ? new Intent(target).setPackage(mState.packageName) : target;
    }

    public ResolveInfo resolveLocalActivity(Intent intent) {
        return resolveActivity(local(intent), MATCH_DEFAULT_ONLY);
    }

    ResolveInfo resolveLocalService(Intent intent) {
        return resolveService(local(intent), 0);
    }

    @Override public ResolveInfo resolveActivity(Intent intent, int flags) {
        List<ResolveInfo> list = queryIntentActivities(intent, flags);
        return list.isEmpty() ? null : list.get(0);
    }
    @Override public ResolveInfo resolveActivity(Intent intent, ResolveInfoFlags flags) {
        return resolveActivity(intent, flags != null ? (int) flags.getValue() : 0);
    }
    @Override public List<ResolveInfo> queryIntentActivities(Intent intent, int flags) {
        List<ResolveInfo> list = mResolver.query(
                "queryIntentActivities", mContext.getContentResolver(), intent, flags, GET_ACTIVITIES);
        if (list.isEmpty() && intent != null && intent.getPackage() == null
                && HostDocumentsProvider.isSystemPickerIntent(intent)) {
            List<ResolveInfo> withPicker = new ArrayList<>(1);
            withPicker.add(HostDocumentsProvider.createPickerResolveInfo());
            return withPicker;
        }
        return list;
    }
    @Override public List<ResolveInfo> queryIntentActivities(Intent intent, ResolveInfoFlags flags) {
        return queryIntentActivities(intent, flags != null ? (int) flags.getValue() : 0);
    }
    @Override public List<ResolveInfo> queryIntentActivityOptions(ComponentName caller, Intent[] specifics,
                                                                  Intent intent, int flags) {
        TelemetryLog.record(TelemetryLog.Tier.HANDLED, "PackageManager", "queryIntentActivityOptions");
        List<ResolveInfo> result = new ArrayList<>();
        HashSet<ComponentName> seen = new HashSet<>();
        if (caller != null) seen.add(caller);
        if (specifics != null) {
            for (int i = 0; i < specifics.length; i++) {
                if (specifics[i] == null) continue;
                ResolveInfo r = resolveActivity(specifics[i], flags);
                if (r == null || !seen.add(component(r))) continue;
                r.specificIndex = i;
                result.add(r);
            }
        }
        for (ResolveInfo r : queryIntentActivities(intent, flags)) {
            if (seen.add(component(r))) result.add(r);
        }
        return result;
    }
    private static ComponentName component(ResolveInfo r) {
        return new ComponentName(r.activityInfo.packageName, r.activityInfo.name);
    }
    @Override public List<ResolveInfo> queryIntentActivityOptions(ComponentName caller, List<Intent> specifics,
                                                                  Intent intent, ResolveInfoFlags flags) {
        return queryIntentActivityOptions(caller, specifics == null ? null : specifics.toArray(new Intent[0]),
                intent, flags != null ? (int) flags.getValue() : 0);
    }
    @Override public List<ResolveInfo> queryBroadcastReceivers(Intent intent, int flags) {
        return mResolver.query("queryBroadcastReceivers", mContext.getContentResolver(), intent, flags, GET_RECEIVERS);
    }
    @Override public List<ResolveInfo> queryBroadcastReceivers(Intent intent, ResolveInfoFlags flags) {
        return queryBroadcastReceivers(intent, flags != null ? (int) flags.getValue() : 0);
    }
    @Override public ResolveInfo resolveService(Intent intent, int flags) {
        List<ResolveInfo> list = queryIntentServices(intent, flags);
        return list.isEmpty() ? null : list.get(0);
    }
    @Override public ResolveInfo resolveService(Intent intent, ResolveInfoFlags flags) {
        return resolveService(intent, flags != null ? (int) flags.getValue() : 0);
    }
    @Override public List<ResolveInfo> queryIntentServices(Intent intent, int flags) {
        return mResolver.query("queryIntentServices", mContext.getContentResolver(), intent, flags, GET_SERVICES);
    }
    @Override public List<ResolveInfo> queryIntentServices(Intent intent, ResolveInfoFlags flags) {
        return queryIntentServices(intent, flags != null ? (int) flags.getValue() : 0);
    }
    @Override public List<ResolveInfo> queryIntentContentProviders(Intent intent, int flags) {
        return mResolver.query("queryIntentContentProviders", mContext.getContentResolver(), intent, flags, GET_PROVIDERS);
    }
    @Override public List<ResolveInfo> queryIntentContentProviders(Intent intent, ResolveInfoFlags flags) {
        return queryIntentContentProviders(intent, flags != null ? (int) flags.getValue() : 0);
    }
    @Override public ProviderInfo resolveContentProvider(String name, int flags) {
        if (name == null) return null;
        for (ProviderInfo provider : queryContentProviders(null, 0, flags)) {
            if (provider.authority != null && Arrays.asList(provider.authority.split(";")).contains(name)) {
                return provider;
            }
        }
        return null;
    }
    @Override public ProviderInfo resolveContentProvider(String name, ComponentInfoFlags flags) {
        return resolveContentProvider(name, flags != null ? (int) flags.getValue() : 0);
    }
    @Override public List<ProviderInfo> queryContentProviders(String processName, int uid, int flags) {
        List<ProviderInfo> result = new ArrayList<>();
        for (PackageInfo pkg : getInstalledPackages(flags | GET_PROVIDERS)) {
            if (pkg.providers == null) continue;
            for (ProviderInfo provider : pkg.providers) {
                if (!HostIntentResolver.enabled(provider, flags)) continue;
                if (processName == null || (processName.equals(provider.processName)
                        && uid == pkg.applicationInfo.uid)) result.add(provider);
            }
        }
        result.sort((a, b) -> Integer.compare(b.initOrder, a.initOrder));
        return result;
    }
    @Override public List<ProviderInfo> queryContentProviders(String processName, int uid, ComponentInfoFlags flags) {
        return queryContentProviders(processName, uid, flags != null ? (int) flags.getValue() : 0);
    }
    @Override public InstrumentationInfo getInstrumentationInfo(ComponentName name, int flags)
            throws NameNotFoundException {
        PackageInfo pkg = getPackageInfo(name.getPackageName(), GET_INSTRUMENTATION | flags);
        if (pkg.instrumentation != null) {
            for (InstrumentationInfo i : pkg.instrumentation) {
                if (i.name.equals(name.getClassName())) return i;
            }
        }
        throw new NameNotFoundException(name.toString());
    }
    @Override public List<InstrumentationInfo> queryInstrumentation(String targetPackage, int flags) {
        List<InstrumentationInfo> result = new ArrayList<>();
        for (PackageInfo pkg : getInstalledPackages(GET_INSTRUMENTATION | flags)) {
            if (pkg.instrumentation == null) continue;
            for (InstrumentationInfo i : pkg.instrumentation) {
                if (targetPackage == null || targetPackage.equals(i.targetPackage)) result.add(i);
            }
        }
        return result;
    }
    @Override public Drawable getDrawable(String name, int id, ApplicationInfo app) {
        if (id == 0) return null;
        try {
            return mCatalog.resources(name).getDrawable(id, null);
        } catch (NameNotFoundException | Resources.NotFoundException e) {
            return null;
        }
    }
    // Framework-only virtual methods used by PackageItemInfo.loadIcon.
    public Drawable loadUnbadgedItemIcon(PackageItemInfo item, ApplicationInfo app) {
        Drawable icon = getDrawable(item.packageName, item.icon, app);
        if (icon == null && app != null && app != item) icon = getDrawable(app.packageName, app.icon, app);
        return icon != null ? icon : getDefaultActivityIcon();
    }
    public Drawable loadItemIcon(PackageItemInfo item, ApplicationInfo app) {
        return loadUnbadgedItemIcon(item, app);
    }
    @Override public Drawable getActivityIcon(ComponentName name) throws NameNotFoundException {
        return getActivityInfo(name, 0).loadIcon(this);
    }
    @Override public Drawable getActivityIcon(Intent intent) throws NameNotFoundException {
        if (intent.getComponent() != null) return getActivityIcon(intent.getComponent());
        ResolveInfo result = resolveActivity(intent, 0);
        if (result == null) throw new NameNotFoundException(intent.toString());
        return result.activityInfo.loadIcon(this);
    }
    @Override public Drawable getActivityBanner(ComponentName activityName) { return null; }
    @Override public Drawable getActivityBanner(Intent intent) { return null; }
    @Override public Drawable getDefaultActivityIcon() {
        return Resources.getSystem().getDrawable(android.R.drawable.sym_def_app_icon, null);
    }
    @Override public Drawable getApplicationIcon(ApplicationInfo info) { return info.loadIcon(this); }
    @Override public Drawable getApplicationIcon(String name) throws NameNotFoundException {
        return getApplicationIcon(getApplicationInfo(name, 0));
    }
    @Override public Drawable getApplicationBanner(ApplicationInfo info) { return null; }
    @Override public Drawable getApplicationBanner(String packageName) { return null; }
    @Override public Drawable getActivityLogo(ComponentName activityName) { return null; }
    @Override public Drawable getActivityLogo(Intent intent) { return null; }
    @Override public Drawable getApplicationLogo(ApplicationInfo info) { return null; }
    @Override public Drawable getApplicationLogo(String packageName) { return null; }
    @Override public Drawable getUserBadgedIcon(Drawable drawable, UserHandle user) { return drawable; }
    @Override public Drawable getUserBadgedDrawableForDensity(Drawable drawable, UserHandle user, Rect badgeLocation, int badgeDensity) { return drawable; }
    @Override public CharSequence getUserBadgedLabel(CharSequence label, UserHandle user) { return label; }
    @Override public CharSequence getText(String name, int id, ApplicationInfo app) {
        try {
            return mCatalog.resources(name).getText(id);
        } catch (NameNotFoundException | Resources.NotFoundException e) {
            return null;
        }
    }
    @Override public XmlResourceParser getXml(String name, int id, ApplicationInfo app) {
        try {
            return mCatalog.resources(name).getXml(id);
        } catch (NameNotFoundException | Resources.NotFoundException e) {
            return null;
        }
    }
    @Override public void verifyPendingInstall(int id, int verificationCode) {}
    @Override public void extendVerificationTimeout(int id, int verificationCodeAtTimeout, long millisecondsFromNow) {}
    @Override public void setInstallerPackageName(String targetPackage, String installerPackageName) {}
    @Override public String getInstallerPackageName(String packageName) { return null; }
    @Override public void addPackageToPreferred(String packageName) {}
    @Override public void removePackageFromPreferred(String packageName) {}
    @Override public List<PackageInfo> getPreferredPackages(int flags) { return Collections.emptyList(); }
    @Override public void addPreferredActivity(IntentFilter filter, int match, ComponentName[] set, ComponentName activity) {}
    @Override public void clearPackagePreferredActivities(String packageName) {}
    @Override public int getPreferredActivities(List<IntentFilter> outFilters, List<ComponentName> outActivities, String packageName) { return 0; }
    @Override public void setComponentEnabledSetting(ComponentName name, int newState, int flags) {
        mCatalog.setComponentState(name, newState);
    }
    @Override public int getComponentEnabledSetting(ComponentName name) {
        return mCatalog.componentState(name);
    }
    @Override public void setApplicationEnabledSetting(String name, int newState, int flags) {
        mCatalog.setAppState(name, newState);
    }
    @Override public int getApplicationEnabledSetting(String name) {
        return mCatalog.appState(name);
    }
    @Override public boolean isSafeMode() { return false; }
    @Override public void setApplicationCategoryHint(String packageName, int categoryHint) {}
    @Override public synchronized PackageInstaller getPackageInstaller() {
        if (mInstaller != null) return mInstaller;
        try {
            // The catalog has no install sessions. Keep the local interface stable
            // so callbacks can be registered and removed on the same installer.
            Class<?> api = Class.forName("android.content.pm.IPackageInstaller");
            Object service = HostServiceRegistry.createLocalAidlInterface(api.getName(), (proxy, method, args) -> {
                switch (method.getName()) {
                    case "getMySessions":
                    case "getAllSessions":
                    case "getStagedSessions":
                        return method.getReturnType().getConstructor(List.class)
                                .newInstance(Collections.emptyList());
                    case "getSessionInfo":
                    case "registerCallback":
                    case "unregisterCallback":
                        return null;
                    default:
                        throw new UnsupportedOperationException("Read-only package catalog: " + method.getName());
                }
            });
            mInstaller = PackageInstaller.class.getConstructor(api, String.class, String.class, int.class)
                    .newInstance(service, mState.packageName, mContext.getAttributionTag(), 0);
            return mInstaller;
        } catch (Exception e) {
            throw new IllegalStateException("Unable to initialize PackageInstaller", e);
        }
    }
    @Override public boolean canRequestPackageInstalls() { return false; }
}
