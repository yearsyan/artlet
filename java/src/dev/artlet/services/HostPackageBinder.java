package dev.artlet.services;

import android.content.ComponentName;
import android.content.Intent;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageManager;
import android.content.pm.VersionedPackage;
import android.os.Build;

import com.android.internal.compat.CompatibilityRules;

import java.lang.reflect.Method;
import java.util.List;

import dev.artlet.window.HostContext;

/** Keep framework IPackageManager queries on the same catalog as Context.getPackageManager(). */
final class HostPackageBinder {
    private HostPackageBinder() {}

    private static Object slice(Method method, List<?> items) throws ReflectiveOperationException {
        return method.getReturnType().getConstructor(List.class).newInstance(items);
    }

    private static HostPackageManager packageManager() {
        HostServiceRegistry.ActivityManagerBridge bridge = HostServiceRegistry.getActivityManagerBridge();
        HostContext context = bridge == null ? null : bridge.applicationContext();
        return context == null ? null : context.getHostPackageManager();
    }

    // Match framework in-process checks when a caller queries a package or UID via Binder.
    static Object invokeCompat(Object proxy, Method method, Object[] args) {
        switch (method.getName()) {
            case "isChangeEnabled":
                ApplicationInfo info = (ApplicationInfo) args[1];
                return CompatibilityRules.isChangeEnabled((long) args[0],
                        info == null ? Build.VERSION.SDK_INT : info.targetSdkVersion);
            case "isChangeEnabledByPackageName":
                return enabledForPackage((long) args[0], packageManager(), (String) args[1]);
            case "isChangeEnabledByUid":
                HostPackageManager pm = packageManager();
                String[] packages = pm == null ? null : pm.getPackagesForUid((int) args[1]);
                if (packages == null || packages.length == 0) {
                    return CompatibilityRules.isChangeEnabled((long) args[0], Build.VERSION.SDK_INT);
                }
                for (String pkg : packages) {
                    if (!enabledForPackage((long) args[0], pm, pkg)) return false;
                }
                return true;
            default:
                return HostServiceRegistry.UNHANDLED;
        }
    }

    private static boolean enabledForPackage(long id, HostPackageManager pm, String pkg) {
        int target = Build.VERSION.SDK_INT;
        if (pm != null && pkg != null && !"android".equals(pkg)) {
            try {
                target = pm.getApplicationInfo(pkg, 0).targetSdkVersion;
            } catch (PackageManager.NameNotFoundException ignored) {
                // Unknown packages have no application-specific target.
            }
        }
        return CompatibilityRules.isChangeEnabled(id, target);
    }

    static Object invoke(Object proxy, Method method, Object[] args) throws Exception {
        HostPackageManager pm = packageManager();
        String name = method.getName();
        if ("checkUidPermission".equals(name)) {
            if (pm == null) return PackageManager.PERMISSION_DENIED;
            String pkg = pm.getNameForUid((int) args[1]);
            return pm.checkPermission((String) args[0], pkg);
        }
        if ("checkPermission".equals(name)) {
            if (pm == null || (int) args[2] != 0) return PackageManager.PERMISSION_DENIED;
            return pm.checkPermission((String) args[0], (String) args[1]);
        }
        if (pm == null) {
            // During bootstrap the application context does not exist yet.
            if ("getPackageUid".equals(name)) return -1;
            return HostServiceRegistry.UNHANDLED;
        }
        switch (name) {
            case "getNameForUid": return pm.getNameForUid((int) args[0]);
            case "getPackagesForUid": return pm.getPackagesForUid((int) args[0]);
            case "hasSystemFeature": return pm.hasSystemFeature((String) args[0], (int) args[1]);
            case "getSystemSharedLibraryNames": return pm.getSystemSharedLibraryNames();
            case "isPackageAvailable": case "getPackageUid": case "getPackageInfo":
            case "getApplicationInfo": case "getPackageInfoVersioned":
            case "getActivityInfo": case "getReceiverInfo": case "getServiceInfo": case "getProviderInfo":
            case "getInstalledPackages": case "getInstalledApplications": case "resolveContentProvider":
            case "resolveIntent": case "resolveService": case "queryIntentActivities":
            case "queryIntentReceivers": case "queryIntentServices": case "queryIntentContentProviders":
                break;
            default: return HostServiceRegistry.UNHANDLED;
        }
        if ((int) args[args.length - 1] != 0)
            throw new HostServiceRegistry.AccessDenied("Cross-user package query");
        try {
            switch (name) {
                case "isPackageAvailable": return pm.getApplicationInfo((String) args[0], 0) != null;
                case "getInstalledPackages":
                    return slice(method, pm.getInstalledPackages(PackageManager.PackageInfoFlags.of((long) args[0])));
                case "getInstalledApplications":
                    return slice(method, pm.getInstalledApplications(PackageManager.ApplicationInfoFlags.of((long) args[0])));
            }
            long flags = (long) args[args.length - 2];
            switch (name) {
                case "getPackageUid": return pm.getPackageUid((String) args[0], PackageManager.PackageInfoFlags.of(flags));
                case "getPackageInfo": return pm.getPackageInfo((String) args[0], PackageManager.PackageInfoFlags.of(flags));
                case "getPackageInfoVersioned":
                    return pm.getPackageInfo((VersionedPackage) args[0], PackageManager.PackageInfoFlags.of(flags));
                case "getApplicationInfo":
                    return pm.getApplicationInfo((String) args[0], PackageManager.ApplicationInfoFlags.of(flags));
                case "getActivityInfo": return pm.getActivityInfo((ComponentName) args[0], (int) flags);
                case "getReceiverInfo": return pm.getReceiverInfo((ComponentName) args[0], (int) flags);
                case "getServiceInfo": return pm.getServiceInfo((ComponentName) args[0], (int) flags);
                case "getProviderInfo": return pm.getProviderInfo((ComponentName) args[0], (int) flags);
                case "resolveContentProvider": return pm.resolveContentProvider((String) args[0], (int) flags);
                case "resolveIntent": return pm.resolveActivity((Intent) args[0], (int) flags);
                case "resolveService": return pm.resolveService((Intent) args[0], (int) flags);
                case "queryIntentActivities": return slice(method, pm.queryIntentActivities((Intent) args[0], (int) flags));
                case "queryIntentReceivers": return slice(method, pm.queryBroadcastReceivers((Intent) args[0], (int) flags));
                case "queryIntentServices": return slice(method, pm.queryIntentServices((Intent) args[0], (int) flags));
                case "queryIntentContentProviders":
                    return slice(method, pm.queryIntentContentProviders((Intent) args[0], (int) flags));
                default: return HostServiceRegistry.UNHANDLED;
            }
        } catch (PackageManager.NameNotFoundException missing) {
            if ("getPackageUid".equals(name)) return -1;
            if ("isPackageAvailable".equals(name)) return false;
            return null;
        }
    }
}
