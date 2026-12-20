package dev.artlet.services;

import android.app.AlarmManager;
import android.app.NotificationChannel;
import android.app.NotificationChannelGroup;
import android.app.NotificationManager;
import android.app.UiModeManager;
import android.app.WallpaperManager;
import android.content.Context;
import android.content.res.Configuration;
import android.os.Handler;
import android.os.Looper;
import android.os.PowerManager;
import android.os.Vibrator;
import android.os.VibratorManager;

import java.lang.reflect.Constructor;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.atomic.AtomicInteger;

import static dev.artlet.services.HostServiceRegistry.UNHANDLED;

/**
 * In-process Android system managers commonly required at startup by modern Jetpack & Material3
 * applications (NotificationManager, Vibrator / VibratorManager, PowerManager, AlarmManager,
 * UiModeManager) without requiring system_server or /dev/binder.
 */
public final class HostSystemManagers {
    private static final ConcurrentHashMap<String, NotificationChannel> CHANNELS =
            new ConcurrentHashMap<>();
    private static final ConcurrentHashMap<String, NotificationChannelGroup> CHANNEL_GROUPS =
            new ConcurrentHashMap<>();
    private static final AtomicInteger sNightMode = new AtomicInteger(UiModeManager.MODE_NIGHT_NO);

    private HostSystemManagers() {}

    public static void registerAll() throws Exception {
        HostServiceRegistry.registerLocalAidlService(
                Context.NOTIFICATION_SERVICE,
                "android.app.INotificationManager",
                HostSystemManagers::handleNotificationCall);

        HostServiceRegistry.registerLocalAidlService(
                Context.VIBRATOR_MANAGER_SERVICE,
                "android.os.IVibratorManagerService",
                (proxy, method, args) -> {
                    String name = method.getName();
                    if ("getVibratorIds".equals(name)) {
                        return new int[0];
                    }
                    return UNHANDLED;
                });

        HostServiceRegistry.registerLocalAidlService(
                Context.POWER_SERVICE,
                "android.os.IPowerManager",
                (proxy, method, args) -> {
                    String name = method.getName();
                    if ("isInteractive".equals(name) || "isScreenOn".equals(name)
                            || "isDisplayInteractive".equals(name)) {
                        return VirtualDeviceConfig.get().power.interactive;
                    }
                    if ("isPowerSaveMode".equals(name)) return VirtualDeviceConfig.get().power.powerSave;
                    if ("isDeviceIdleMode".equals(name)
                            || "isLightDeviceIdleMode".equals(name)
                            || "isIgnoringBatteryOptimizations".equals(name)) {
                        return Boolean.FALSE;
                    }
                    return UNHANDLED;
                });

        java.util.Set<Object> thermalListeners = java.util.Collections.newSetFromMap(
                new java.util.IdentityHashMap<>());
        HostServiceRegistry.registerLocalAidlService(
                "thermalservice",
                "android.os.IThermalService",
                (proxy, method, args) -> {
                    String name = method.getName();
                    if ("getCurrentThermalStatus".equals(name)) return PowerManager.THERMAL_STATUS_NONE;
                    if ("registerThermalStatusListener".equals(name)) {
                        synchronized (thermalListeners) {
                            if (!thermalListeners.add(args[0])) return false;
                        }
                        method.getParameterTypes()[0].getMethod("onStatusChange", int.class)
                                .invoke(args[0], PowerManager.THERMAL_STATUS_NONE);
                        return true;
                    }
                    if ("unregisterThermalStatusListener".equals(name)) {
                        synchronized (thermalListeners) { return thermalListeners.remove(args[0]); }
                    }
                    return UNHANDLED;
                });

        HostServiceRegistry.registerLocalAidlService(
                Context.ALARM_SERVICE,
                "android.app.IAlarmManager",
                (proxy, method, args) -> {
                    if ("canScheduleExactAlarms".equals(method.getName())) {
                        return HostServiceRegistry.partial(Boolean.TRUE);
                    }
                    return UNHANDLED;
                });

        HostServiceRegistry.registerLocalAidlService(
                Context.UI_MODE_SERVICE,
                "android.app.IUiModeManager",
                (proxy, method, args) -> {
                    String name = method.getName();
                    if ("getCurrentModeType".equals(name)) {
                        return Configuration.UI_MODE_TYPE_NORMAL;
                    }
                    if ("getNightMode".equals(name)) {
                        return sNightMode.get();
                    }
                    if (("setNightMode".equals(name) || "setApplicationNightMode".equals(name))
                            && args != null && args.length > 0 && args[0] instanceof Integer) {
                        sNightMode.set((Integer) args[0]);
                        return null;
                    }
                    if ("getContrast".equals(name)) {
                        return 0.0f;
                    }
                    return UNHANDLED;
                });

        HostServiceRegistry.registerLocalAidlService(
                Context.WALLPAPER_SERVICE,
                "android.app.IWallpaperManager",
                (proxy, method, args) -> {
                    String name = method.getName();
                    if ("isWallpaperSupported".equals(name) || "isSetWallpaperAllowed".equals(name)) {
                        return Boolean.FALSE;
                    }
                    if ("getWallpaperColors".equals(name)) {
                        return null;
                    }
                    return UNHANDLED;
                });

        HostServiceRegistry.registerLocalAidlService(
                "deviceidle",
                "android.os.IDeviceIdleController",
                (proxy, method, args) -> {
                    String name = method.getName();
                    if ("isPowerSaveWhitelistApp".equals(name)
                            || "isPowerSaveWhitelistExceptIdleApp".equals(name)) {
                        return Boolean.FALSE;
                    }
                    if ("getFullPowerWhitelist".equals(name)
                            || "getFullPowerWhitelistExceptIdle".equals(name)
                            || "getSystemPowerWhitelist".equals(name)
                            || "getSystemPowerWhitelistExceptIdle".equals(name)
                            || "getUserPowerWhitelist".equals(name)) {
                        return new String[0];
                    }
                    if ("getAppIdWhitelist".equals(name)
                            || "getAppIdWhitelistExceptIdle".equals(name)
                            || "getAppIdTempWhitelist".equals(name)
                            || "getAppIdUserWhitelist".equals(name)) {
                        return new int[0];
                    }
                    return UNHANDLED;
                });

        HostServiceRegistry.registerLocalAidlService(
                Context.APPWIDGET_SERVICE,
                "com.android.internal.appwidget.IAppWidgetService",
                (proxy, method, args) -> {
                    String name = method.getName();
                    if (name.startsWith("getInstalledProviders")) {
                        return wrapParceledList(Collections.emptyList());
                    }
                    if ("getAppWidgetIds".equals(name) || "getAppWidgetIdsForHost".equals(name)) {
                        return new int[0];
                    }
                    return UNHANDLED;
                });

        HostServiceRegistry.registerLocalAidlService(
                Context.ACCOUNT_SERVICE,
                "android.accounts.IAccountManager",
                (proxy, method, args) -> HostServiceRegistry.partial(handleAccountManagerCall(proxy, method, args)));

        // Initialize Android 15+ ProfilingFrameworkInitializer with a real ProfilingServiceManager.
        // Leaving "profiling_service" unregistered lets AOSP ProfilingManager cleanly deliver its
        // built-in ERROR_UNKNOWN ("ProfilingService is not available") callback to callers.
        try {
            Class<?> psmCls = Class.forName("android.os.ProfilingServiceManager");
            Class<?> pfiCls = Class.forName("android.os.ProfilingFrameworkInitializer");
            Object existing = pfiCls.getMethod("getProfilingServiceManager").invoke(null);
            if (existing == null) {
                Object psm = psmCls.getDeclaredConstructor().newInstance();
                pfiCls.getMethod("setProfilingServiceManager", psmCls).invoke(null, psm);
            }
        } catch (Throwable ignored) {
            // Optional if framework-profiling.jar is absent.
        }

        // TrafficStats / INetworkStatsService facade reporting TrafficStats.UNSUPPORTED (-1)
        // when host Linux lacks Android eBPF per-UID traffic accounting.
        installTrafficStatsService();

        // Install the registerers before the framework caches its telephony interfaces.
        try {
            Class<?> tsmCls = Class.forName("android.os.TelephonyServiceManager");
            Class<?> tfiCls = Class.forName("android.telephony.TelephonyFrameworkInitializer");
            Object existing = tfiCls.getMethod("getTelephonyServiceManager").invoke(null);
            if (existing == null) {
                Object tsm = tsmCls.getDeclaredConstructor().newInstance();
                tfiCls.getMethod("setTelephonyServiceManager", tsmCls).invoke(null, tsm);
            }
        } catch (ClassNotFoundException ignored) {
            // Optional in packs without the telephony framework.
            return;
        }
        HostTelephony.install();
    }

    private static void installTrafficStatsService() {
        try {
            Class<?> inssCls = Class.forName("android.net.INetworkStatsService");
            Object svc = HostServiceRegistry.createLocalAidlInterface(
                    "android.net.INetworkStatsService", (proxy, method, args) -> {
                        String name = method.getName();
                        if ("getRateLimitCacheConfig".equals(name)) {
                            try {
                                // Use method.getReturnType() directly so jarjar-relocated names work cleanly.
                                Class<?> cfgCls = method.getReturnType();
                                Class<?> unsafeCls = Class.forName("sun.misc.Unsafe");
                                java.lang.reflect.Field uField = unsafeCls.getDeclaredField("theUnsafe");
                                uField.setAccessible(true);
                                Object unsafe = uField.get(null);
                                // Zero-initialized instance has isCacheEnabled=false (direct service queries).
                                return unsafeCls.getMethod("allocateInstance", Class.class)
                                        .invoke(unsafe, cfgCls);
                            } catch (Throwable ignored) {
                                return null;
                            }
                        }
                        if ("getUidStats".equals(name)
                                || "getTotalStats".equals(name)
                                || "getIfaceStats".equals(name)
                                || "getDataLayerSnapshotForUid".equals(name)) {
                            return null;
                        }
                        if ("getMobileIfaces".equals(name)) {
                            return new String[0];
                        }
                        if ("incrementOperationCount".equals(name)) {
                            return null;
                        }
                        return UNHANDLED;
                    });
            Class<?> tsCls = Class.forName("android.net.TrafficStats");
            java.lang.reflect.Field f = tsCls.getDeclaredField("sStatsService");
            f.setAccessible(true);
            f.set(null, svc);
        } catch (Throwable ignored) {
            // Optional if framework-connectivity-t.jar is absent.
        }
    }

    private static Object handleAccountManagerCall(Object proxy, Method method, Object[] args) {
        String name = method.getName();
        // Sync queries returning Account[]
        if ("getAccountsForPackage".equals(name)
                || "getAccountsByTypeForPackage".equals(name)
                || "getAccountsAsUser".equals(name)) {
            return new android.accounts.Account[0];
        }
        if ("getAuthenticatorTypes".equals(name)) {
            return new android.accounts.AuthenticatorDescription[0];
        }
        // Sync queries returning Map
        if ("getAccountsAndVisibilityForPackage".equals(name)
                || "getPackagesAndVisibilityForAccount".equals(name)) {
            return Collections.emptyMap();
        }
        // Sync queries returning int / boolean / String / IntentSender
        if ("getAccountVisibility".equals(name)) {
            return android.accounts.AccountManager.VISIBILITY_NOT_VISIBLE;
        }
        if ("addAccountExplicitly".equals(name)
                || "addAccountExplicitlyWithVisibility".equals(name)
                || "removeAccountExplicitly".equals(name)
                || "accountAuthenticated".equals(name)
                || "someUserHasAccount".equals(name)
                || "setAccountVisibility".equals(name)
                || "hasAccountAccess".equals(name)) {
            return Boolean.FALSE;
        }
        if ("getPassword".equals(name)
                || "getUserData".equals(name)
                || "peekAuthToken".equals(name)
                || "getPreviousName".equals(name)
                || "createRequestAccountAccessIntentSenderAsUser".equals(name)) {
            return null;
        }
        // Sync void mutations / listener hooks
        if ("invalidateAuthToken".equals(name)
                || "setAuthToken".equals(name)
                || "setPassword".equals(name)
                || "clearPassword".equals(name)
                || "setUserData".equals(name)
                || "updateAppPermission".equals(name)
                || "addSharedAccountsFromParentUser".equals(name)
                || "registerAccountListener".equals(name)
                || "unregisterAccountListener".equals(name)
                || "onAccountAccessed".equals(name)) {
            return null;
        }
        // Async void methods whose first argument is IAccountManagerResponse.
        Object response = (args != null && args.length >= 1) ? args[0] : null;
        if ("getAccountsByFeatures".equals(name) || "getAccountByTypeAndFeatures".equals(name)) {
            android.os.Bundle res = new android.os.Bundle();
            res.putParcelableArray(android.accounts.AccountManager.KEY_ACCOUNTS,
                    new android.accounts.Account[0]);
            deliverAccountResponseResult(response, res);
            return null;
        }
        if ("hasFeatures".equals(name) || "isCredentialsUpdateSuggested".equals(name)) {
            android.os.Bundle res = new android.os.Bundle();
            res.putBoolean(android.accounts.AccountManager.KEY_BOOLEAN_RESULT, false);
            deliverAccountResponseResult(response, res);
            return null;
        }
        if ("getAuthToken".equals(name)
                || "addAccount".equals(name)
                || "addAccountAsUser".equals(name)
                || "updateCredentials".equals(name)
                || "editProperties".equals(name)
                || "confirmCredentialsAsUser".equals(name)
                || "getAuthTokenLabel".equals(name)
                || "renameAccount".equals(name)
                || "removeAccountAsUser".equals(name)
                || "copyAccountToUser".equals(name)
                || "startAddAccountSession".equals(name)
                || "startUpdateCredentialsSession".equals(name)
                || "finishSessionAsUser".equals(name)) {
            deliverAccountResponseError(
                    response,
                    android.accounts.AccountManager.ERROR_CODE_UNSUPPORTED_OPERATION,
                    "Account authenticator is not available on Artlet virtual device");
            return null;
        }
        return UNHANDLED;
    }

    private static void deliverAccountResponseResult(Object response, android.os.Bundle bundle) {
        if (response == null) return;
        try {
            Method onResult = response.getClass().getMethod("onResult", android.os.Bundle.class);
            onResult.invoke(response, bundle);
        } catch (Throwable t) {
            System.err.println("[Artlet][AccountManager] Failed to deliver onResult: " + t);
        }
    }

    private static void deliverAccountResponseError(Object response, int code, String msg) {
        if (response == null) return;
        try {
            Method onError = response.getClass().getMethod("onError", int.class, String.class);
            onError.invoke(response, code, msg);
        } catch (Throwable t) {
            System.err.println("[Artlet][AccountManager] Failed to deliver onError: " + t);
        }
    }

    private static Object handleNotificationCall(Object proxy, Method method, Object[] args) {
        String name = method.getName();
        if ("areNotificationsEnabled".equals(name) || "areNotificationsEnabledForPackage".equals(name)) {
            return Boolean.TRUE;
        }
        if ("getPackageImportance".equals(name)) {
            return NotificationManager.IMPORTANCE_DEFAULT;
        }
        if ("createNotificationChannels".equals(name)
                || "createNotificationChannelsForPackage".equals(name)) {
            for (Object item : unwrapParceledList(args)) {
                if (item instanceof NotificationChannel) {
                    NotificationChannel ch = (NotificationChannel) item;
                    if (ch.getId() != null) {
                        CHANNELS.put(ch.getId(), ch);
                    }
                }
            }
            return null;
        }
        if ("createNotificationChannelGroups".equals(name)) {
            for (Object item : unwrapParceledList(args)) {
                if (item instanceof NotificationChannelGroup) {
                    NotificationChannelGroup g = (NotificationChannelGroup) item;
                    if (g.getId() != null) {
                        CHANNEL_GROUPS.put(g.getId(), g);
                    }
                }
            }
            return null;
        }
        if ("deleteNotificationChannel".equals(name) && args != null && args.length >= 2) {
            Object id = args[args.length - 1];
            if (id instanceof String) {
                CHANNELS.remove(id);
            }
            return null;
        }
        if ("deleteNotificationChannelGroup".equals(name) && args != null && args.length >= 2) {
            Object id = args[args.length - 1];
            if (id instanceof String) {
                CHANNEL_GROUPS.remove(id);
            }
            return null;
        }
        if ("getNotificationChannel".equals(name) || "getNotificationChannelForPackage".equals(name)) {
            String chId = findStringArg(args, name.equals("getNotificationChannel") ? 3 : 2);
            return chId != null ? CHANNELS.get(chId) : null;
        }
        if ("getNotificationChannelGroup".equals(name)
                || "getNotificationChannelGroupForPackage".equals(name)) {
            String grpId = findStringArg(args, name.equals("getNotificationChannelGroup") ? 1 : 0);
            return grpId != null ? CHANNEL_GROUPS.get(grpId) : null;
        }
        if (name.startsWith("getNotificationChannels")) {
            return wrapParceledList(new ArrayList<>(CHANNELS.values()));
        }
        if (name.startsWith("getNotificationChannelGroups")) {
            return wrapParceledList(new ArrayList<>(CHANNEL_GROUPS.values()));
        }
        if ("enqueueNotificationWithTag".equals(name)
                || "cancelNotificationWithTag".equals(name)
                || "cancelAllNotifications".equals(name)
                || "cancelToast".equals(name)
                || "finishToken".equals(name)) {
            return HostServiceRegistry.NO_OP;
        }
        if ("enqueueTextToast".equals(name) || "enqueueToast".equals(name)) {
            CharSequence text = null;
            if (args != null) {
                for (int i = 1; i < args.length; i++) {
                    if (args[i] instanceof CharSequence) {
                        text = (CharSequence) args[i];
                        break;
                    }
                }
            }
            if (text != null) {
                System.err.println("[Artlet][Toast] " + text);
            } else {
                System.err.println("[Artlet][Toast] " + name);
            }
            return HostServiceRegistry.partial(method.getReturnType() == boolean.class ? Boolean.TRUE : null);
        }
        return UNHANDLED;
    }

    private static String findStringArg(Object[] args, int preferredIndex) {
        if (args == null) return null;
        if (preferredIndex >= 0 && preferredIndex < args.length && args[preferredIndex] instanceof String) {
            return (String) args[preferredIndex];
        }
        return null;
    }

    @SuppressWarnings("unchecked")
    private static List<Object> unwrapParceledList(Object[] args) {
        if (args == null) return Collections.emptyList();
        for (Object a : args) {
            if (a != null && a.getClass().getName().endsWith("ParceledListSlice")) {
                try {
                    Object list = a.getClass().getMethod("getList").invoke(a);
                    if (list instanceof List) {
                        return (List<Object>) list;
                    }
                } catch (Throwable ignored) {
                    // Best-effort unwrap.
                }
            }
        }
        return Collections.emptyList();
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

    public static NotificationManager createNotificationManager(Context context) {
        try {
            Constructor<NotificationManager> ctor =
                    NotificationManager.class.getDeclaredConstructor(Context.class);
            ctor.setAccessible(true);
            return ctor.newInstance(context);
        } catch (Throwable t) {
            System.err.println("[Artlet][SystemManagers] NotificationManager init failed: " + t);
            return null;
        }
    }

    public static Vibrator createNullVibrator() {
        try {
            Class<?> nvCls = Class.forName("android.os.NullVibrator");
            return (Vibrator) nvCls.getMethod("getInstance").invoke(null);
        } catch (Throwable t) {
            System.err.println("[Artlet][SystemManagers] NullVibrator init failed: " + t);
            return null;
        }
    }

    public static VibratorManager createVibratorManager(Context context) {
        try {
            Class<?> svmCls = Class.forName("android.os.SystemVibratorManager");
            Constructor<?> ctor = svmCls.getDeclaredConstructor(Context.class);
            ctor.setAccessible(true);
            return (VibratorManager) ctor.newInstance(context);
        } catch (Throwable t) {
            System.err.println("[Artlet][SystemManagers] VibratorManager init failed: " + t);
            return null;
        }
    }

    public static PowerManager createPowerManager(Context context, Looper mainLooper) {
        try {
            Class<?> smCls = Class.forName("android.os.ServiceManager");
            Method getSvc = smCls.getMethod("getService", String.class);
            android.os.IBinder powerBinder = (android.os.IBinder) getSvc.invoke(null, Context.POWER_SERVICE);
            android.os.IBinder thermalBinder = (android.os.IBinder) getSvc.invoke(null, "thermalservice");

            Class<?> ipmCls = Class.forName("android.os.IPowerManager");
            Class<?> ipmStub = Class.forName("android.os.IPowerManager$Stub");
            Object ipm = ipmStub.getMethod("asInterface", android.os.IBinder.class).invoke(null, powerBinder);

            Class<?> itCls = Class.forName("android.os.IThermalService");
            Class<?> itStub = Class.forName("android.os.IThermalService$Stub");
            Object it = itStub.getMethod("asInterface", android.os.IBinder.class).invoke(null, thermalBinder);

            Constructor<PowerManager> ctor = PowerManager.class.getDeclaredConstructor(
                    Context.class, ipmCls, itCls, Handler.class);
            ctor.setAccessible(true);
            return ctor.newInstance(context, ipm, it, new Handler(mainLooper));
        } catch (Throwable t) {
            System.err.println("[Artlet][SystemManagers] PowerManager init failed: " + t);
            return null;
        }
    }

    public static AlarmManager createAlarmManager(Context context) {
        try {
            Class<?> smCls = Class.forName("android.os.ServiceManager");
            android.os.IBinder binder = (android.os.IBinder) smCls.getMethod("getService", String.class)
                    .invoke(null, Context.ALARM_SERVICE);
            Class<?> iamCls = Class.forName("android.app.IAlarmManager");
            Class<?> iamStub = Class.forName("android.app.IAlarmManager$Stub");
            Object iam = iamStub.getMethod("asInterface", android.os.IBinder.class).invoke(null, binder);
            Constructor<AlarmManager> ctor =
                    AlarmManager.class.getDeclaredConstructor(iamCls, Context.class);
            ctor.setAccessible(true);
            return ctor.newInstance(iam, context);
        } catch (Throwable t) {
            System.err.println("[Artlet][SystemManagers] AlarmManager init failed: " + t);
            return null;
        }
    }

    public static UiModeManager createUiModeManager(Context context) {
        try {
            Constructor<UiModeManager> ctor =
                    UiModeManager.class.getDeclaredConstructor(Context.class);
            ctor.setAccessible(true);
            return ctor.newInstance(context);
        } catch (Throwable t) {
            System.err.println("[Artlet][SystemManagers] UiModeManager init failed: " + t);
            return null;
        }
    }

    public static WallpaperManager createWallpaperManager(Context context, Looper mainLooper) {
        try {
            Class<?> smCls = Class.forName("android.os.ServiceManager");
            android.os.IBinder binder = (android.os.IBinder) smCls.getMethod("getService", String.class)
                    .invoke(null, Context.WALLPAPER_SERVICE);
            Class<?> iwmCls = Class.forName("android.app.IWallpaperManager");
            Class<?> iwmStub = Class.forName("android.app.IWallpaperManager$Stub");
            Object iwm = iwmStub.getMethod("asInterface", android.os.IBinder.class).invoke(null, binder);
            Constructor<WallpaperManager> ctor = WallpaperManager.class.getDeclaredConstructor(
                    iwmCls, Context.class, Handler.class);
            ctor.setAccessible(true);
            return ctor.newInstance(iwm, context, new Handler(mainLooper));
        } catch (Throwable t) {
            System.err.println("[Artlet][SystemManagers] WallpaperManager init failed: " + t);
            return null;
        }
    }

    public static Object createDeviceIdleManager(Context context) {
        try {
            Class<?> smCls = Class.forName("android.os.ServiceManager");
            android.os.IBinder binder = (android.os.IBinder) smCls.getMethod("getService", String.class)
                    .invoke(null, "deviceidle");
            Class<?> idicCls = Class.forName("android.os.IDeviceIdleController");
            Class<?> idicStub = Class.forName("android.os.IDeviceIdleController$Stub");
            Object idic = idicStub.getMethod("asInterface", android.os.IBinder.class).invoke(null, binder);
            Class<?> dimCls = Class.forName("android.os.DeviceIdleManager");
            Constructor<?> ctor = dimCls.getDeclaredConstructor(Context.class, idicCls);
            ctor.setAccessible(true);
            return ctor.newInstance(context, idic);
        } catch (Throwable t) {
            System.err.println("[Artlet][SystemManagers] DeviceIdleManager init failed: " + t);
            return null;
        }
    }

    public static Object createPowerExemptionManager(Context context) {
        try {
            Class<?> pemCls = Class.forName("android.os.PowerExemptionManager");
            Constructor<?> ctor = pemCls.getDeclaredConstructor(Context.class);
            ctor.setAccessible(true);
            return ctor.newInstance(context);
        } catch (Throwable t) {
            System.err.println("[Artlet][SystemManagers] PowerExemptionManager init failed: " + t);
            return null;
        }
    }

    public static android.appwidget.AppWidgetManager createAppWidgetManager(Context context) {
        try {
            Class<?> smCls = Class.forName("android.os.ServiceManager");
            android.os.IBinder binder = (android.os.IBinder) smCls.getMethod("getService", String.class)
                    .invoke(null, Context.APPWIDGET_SERVICE);
            Class<?> iawsCls = Class.forName("com.android.internal.appwidget.IAppWidgetService");
            Class<?> iawsStub = Class.forName("com.android.internal.appwidget.IAppWidgetService$Stub");
            Object iaws = iawsStub.getMethod("asInterface", android.os.IBinder.class).invoke(null, binder);
            Constructor<android.appwidget.AppWidgetManager> ctor =
                    android.appwidget.AppWidgetManager.class.getDeclaredConstructor(Context.class, iawsCls);
            ctor.setAccessible(true);
            return ctor.newInstance(context, iaws);
        } catch (Throwable t) {
            System.err.println("[Artlet][SystemManagers] AppWidgetManager init failed: " + t);
            return null;
        }
    }

    public static android.accounts.AccountManager createAccountManager(Context context, Looper mainLooper) {
        try {
            Class<?> smCls = Class.forName("android.os.ServiceManager");
            android.os.IBinder binder = (android.os.IBinder) smCls.getMethod("getService", String.class)
                    .invoke(null, Context.ACCOUNT_SERVICE);
            Class<?> iamCls = Class.forName("android.accounts.IAccountManager");
            Class<?> iamStub = Class.forName("android.accounts.IAccountManager$Stub");
            Object iam = iamStub.getMethod("asInterface", android.os.IBinder.class).invoke(null, binder);
            Constructor<android.accounts.AccountManager> ctor =
                    android.accounts.AccountManager.class.getDeclaredConstructor(
                            Context.class, iamCls, Handler.class);
            ctor.setAccessible(true);
            return ctor.newInstance(context, iam, new Handler(mainLooper));
        } catch (Throwable t) {
            System.err.println("[Artlet][SystemManagers] AccountManager init failed: " + t);
            return null;
        }
    }

    public static android.hardware.SensorManager createSensorManager(Context context, Looper mainLooper) {
        try {
            Class<?> unsafeCls = Class.forName("sun.misc.Unsafe");
            java.lang.reflect.Field theUnsafe = unsafeCls.getDeclaredField("theUnsafe");
            theUnsafe.setAccessible(true);
            Object unsafe = theUnsafe.get(null);

            Class<?> ssmCls = Class.forName("android.hardware.SystemSensorManager");
            Object sm = unsafeCls.getMethod("allocateInstance", Class.class).invoke(unsafe, ssmCls);

            setFieldIfPresent(android.hardware.SensorManager.class, sm, "mSensorListByType",
                    new android.util.SparseArray<>());
            setFieldIfPresent(ssmCls, sm, "mContext", context);
            setFieldIfPresent(ssmCls, sm, "mMainLooper", mainLooper);
            setFieldIfPresent(ssmCls, sm, "mFullSensorsList", new ArrayList<>());
            setFieldIfPresent(ssmCls, sm, "mFullDynamicSensorsList", new ArrayList<>());
            setFieldIfPresent(ssmCls, sm, "mFullRuntimeSensorListByDevice", new android.util.SparseArray<>());
            setFieldIfPresent(ssmCls, sm, "mRuntimeSensorListByDeviceByType", new android.util.SparseArray<>());
            setFieldIfPresent(ssmCls, sm, "mHandleToSensor", new java.util.HashMap<>());
            setFieldIfPresent(ssmCls, sm, "mSensorListeners", new java.util.HashMap<>());
            setFieldIfPresent(ssmCls, sm, "mTriggerListeners", new java.util.HashMap<>());
            setFieldIfPresent(ssmCls, sm, "mDynamicSensorCallbacks", new java.util.HashMap<>());
            setFieldIfPresent(ssmCls, sm, "mDynamicSensorListDirty", Boolean.FALSE);
            return (android.hardware.SensorManager) sm;
        } catch (Throwable t) {
            System.err.println("[Artlet][SystemManagers] SensorManager init failed: " + t);
            return null;
        }
    }

    // Hidden Context constructors, including the registry manager used by TelephonyManager.listen().
    private static Object telephonyClient(Context context, String className) {
        try {
            Constructor<?> ctor = Class.forName(className).getDeclaredConstructor(Context.class);
            ctor.setAccessible(true);
            return ctor.newInstance(context);
        } catch (ReflectiveOperationException e) {
            System.err.println("[Artlet][SystemManagers] Cannot create " + className + ": " + e);
            return null;
        }
    }

    public static android.telephony.TelephonyManager createTelephonyManager(Context context) {
        return (android.telephony.TelephonyManager) telephonyClient(context, "android.telephony.TelephonyManager");
    }

    public static android.telephony.SubscriptionManager createSubscriptionManager(Context context) {
        return (android.telephony.SubscriptionManager) telephonyClient(context, "android.telephony.SubscriptionManager");
    }

    public static Object createTelephonyRegistryManager(Context context) {
        return telephonyClient(context, "android.telephony.TelephonyRegistryManager");
    }

    public static Object createProfilingManager(Context context) {
        try {
            Class<?> pmCls = Class.forName("android.os.ProfilingManager");
            Constructor<?> ctor = pmCls.getDeclaredConstructor(Context.class);
            ctor.setAccessible(true);
            return ctor.newInstance(context);
        } catch (Throwable ignored) {
            return null;
        }
    }

    private static void setFieldIfPresent(Class<?> cls, Object target, String name, Object val) {
        try {
            java.lang.reflect.Field f = cls.getDeclaredField(name);
            f.setAccessible(true);
            f.set(target, val);
        } catch (Throwable ignored) {
            // Optional across Android versions.
        }
    }
}
