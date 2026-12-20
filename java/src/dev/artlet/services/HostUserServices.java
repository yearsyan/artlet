package dev.artlet.services;

import android.app.AppOpsManager;
import android.content.Context;
import android.content.res.Configuration;
import android.content.res.Resources;
import android.os.LocaleList;

import java.io.File;
import java.lang.reflect.Method;

import static dev.artlet.services.HostServiceRegistry.UNHANDLED;

/** One unlocked user per process. Locale overrides belong to the app's data directory. */
public final class HostUserServices {
    private final DeviceState state;
    private final HostSharedPreferences preferences;
    private final LocaleList systemLocales;
    private final Configuration configuration;
    private final Resources resources;

    public HostUserServices(DeviceState state, Configuration configuration, Resources resources) {
        this.state = state;
        this.configuration = configuration;
        this.resources = resources;
        systemLocales = configuration.getLocales();
        preferences = new HostSharedPreferences(new File(state.hostSystemDir(), "locales.xml"));
    }

    public void install() throws Exception {
        HostServiceRegistry.registerLocalAidlService(Context.USER_SERVICE, "android.os.IUserManager",
                this::handleUser);
        HostServiceRegistry.registerLocalAidlService(Context.LOCALE_SERVICE, "android.app.ILocaleManager",
                this::handleLocale);
        HostServiceRegistry.registerLocalAidlService(Context.APP_OPS_SERVICE,
                "com.android.internal.app.IAppOpsService", this::handleAppOps);
        applyLocales(appLocales());
    }

    // A local provider sees the host UID through Binder and the logical UID through PackageManager.
    // Only verify ownership here. An unknown op has no explicit grant.
    private boolean ownsPackage(int uid, String name) {
        return state.packageName.equals(name)
                && (uid == state.logicalUid || uid == android.os.Process.myUid());
    }

    private Object handleAppOps(Object proxy, Method method, Object[] args) {
        switch (method.getName()) {
            case "checkPackage":
                return ownsPackage((int) args[0], (String) args[1])
                        ? AppOpsManager.MODE_ALLOWED : AppOpsManager.MODE_ERRORED;
            case "checkOperation":
            case "checkOperationForDevice":
            case "checkOperationRaw":
            case "checkOperationRawForDevice":
                return ownsPackage((int) args[1], (String) args[2])
                        ? AppOpsManager.MODE_DEFAULT : AppOpsManager.MODE_ERRORED;
            case "checkAudioOperation":
                return ownsPackage((int) args[2], (String) args[3])
                        ? AppOpsManager.MODE_DEFAULT : AppOpsManager.MODE_ERRORED;
            case "permissionToOpCode":
                return -1;
            default:
                return UNHANDLED;
        }
    }

    private Object handleUser(Object proxy, Method method, Object[] args) {
        switch (method.getName()) {
            case "isUserRunning":
            case "isUserUnlocked":
            case "isUserUnlockingOrUnlocked":
                return (int) args[0] == 0;
            case "getProfileIds":
            case "getProfileIdsExcludingHidden":
                return (int) args[0] == 0 ? new int[]{0} : new int[0];
            case "getUserSerialNumber":
            case "getUserHandle":
                return (int) args[0] == 0 ? 0 : -1;
            default:
                return UNHANDLED;
        }
    }

    private LocaleList appLocales() {
        return LocaleList.forLanguageTags(preferences.getString(state.packageName, ""));
    }

    private synchronized Object handleLocale(Object proxy, Method method, Object[] args) {
        String name = method.getName();
        if ("getSystemLocales".equals(name)) return systemLocales;
        if ("getApplicationLocales".equals(name)) {
            return state.packageName.equals(args[0]) && (int) args[1] == 0
                    ? appLocales() : LocaleList.getEmptyLocaleList();
        }
        if ("setApplicationLocales".equals(name)) {
            if (!state.packageName.equals(args[0]) || (int) args[1] != 0) {
                throw new SecurityException("Only the current application's locales may be changed");
            }
            LocaleList locales = (LocaleList) args[2];
            if (!preferences.edit().putString(state.packageName, locales.toLanguageTags()).commit()) {
                throw new IllegalStateException("Failed to persist application locales");
            }
            applyLocales(locales);
            return null;
        }
        return UNHANDLED;
    }

    private void applyLocales(LocaleList locales) {
        LocaleList effective = locales.isEmpty() ? systemLocales
                : LocaleList.forLanguageTags(locales.toLanguageTags() + "," + systemLocales.toLanguageTags());
        LocaleList.setDefault(effective);
        if (!configuration.getLocales().equals(effective)) {
            configuration.setLocales(effective);
            resources.updateConfiguration(configuration, state.createDisplayMetrics());
        }
    }
}
