package dev.artlet.services;

import android.app.KeyguardManager;
import android.content.Context;
import android.content.Intent;
import android.hardware.input.InputManager;
import android.hardware.usb.UsbManager;
import android.os.BatteryManager;
import android.os.Bundle;
import android.os.IBinder;
import android.os.PowerManager;

import java.lang.reflect.Constructor;
import java.lang.reflect.Method;
import java.util.Collections;
import java.util.Map;
import java.util.WeakHashMap;
import java.util.concurrent.ConcurrentHashMap;

import dev.artlet.services.VirtualDeviceConfig.PowerConfig;
import dev.artlet.services.VirtualDeviceConfig.Snapshot;

/** Framework service clients backed exclusively by the current guest's device profile. */
public final class HostDeviceServices {
    public static final String VOICE = "voiceinteraction";
    private static final String VOICE_AIDL = "com.android.internal.app.IVoiceInteractionManagerService";
    private static final String STATS = "com.android.internal.app.IBatteryStats";
    private static final String PROPERTIES = "android.os.IBatteryPropertiesRegistrar";
    private static final Map<BatteryManager, Boolean> batteries = new WeakHashMap<>();
    private static final Map<Object, Integer> listeners = new ConcurrentHashMap<>();
    private static IBinder stats, properties, voice;

    private HostDeviceServices() {}

    static void install() throws Exception {
        HostServiceRegistry.registerLocalAidlService(Context.RESTRICTIONS_SERVICE,
                "android.content.IRestrictionsManager", (p, m, a) -> {
                    switch (m.getName()) {
                        case "getApplicationRestrictions": return new Bundle();
                        case "getApplicationRestrictionsPerAdmin": return Collections.emptyList();
                        case "hasRestrictionsProvider": return false;
                        case "createLocalApprovalIntent": return null;
                        default: return HostServiceRegistry.UNHANDLED;
                    }
                });
        stats = HostServiceRegistry.registerLocalAidlService("batterystats", STATS, (p, m, a) -> {
            PowerConfig power = VirtualDeviceConfig.get().power;
            switch (m.getName()) {
                case "isCharging": return power.plugged != 0;
                case "computeChargeTimeRemaining": return power.level == 100 && power.plugged != 0 ? 0L : -1L;
                case "computeBatteryTimeRemaining": return -1L;
                default: return HostServiceRegistry.UNHANDLED;
            }
        });
        properties = HostServiceRegistry.registerLocalAidlService("batteryproperties", PROPERTIES,
                HostDeviceServices::battery);
        HostServiceRegistry.registerLocalAidlService("trust", "android.app.trust.ITrustManager", (p, m, a) -> {
            Snapshot s = VirtualDeviceConfig.get();
            switch (m.getName()) {
                case "isDeviceLocked": return s.keyguardLocked && s.keyguardSecure;
                case "isDeviceSecure": return s.keyguardSecure;
                case "isTrustUsuallyManaged":
                case "isActiveUnlockRunning": return false;
                default: return HostServiceRegistry.UNHANDLED;
            }
        });
        HostServiceRegistry.registerLocalAidlService(Context.USB_SERVICE, "android.hardware.usb.IUsbManager",
                (p, m, a) -> {
                    switch (m.getName()) {
                        case "getDeviceList": ((Bundle) a[0]).clear(); return null;
                        case "getCurrentAccessory": return null;
                        case "getPorts": return Collections.emptyList();
                        case "hasDevicePermission":
                        case "hasAccessoryPermission":
                        case "isFunctionEnabled": return false;
                        case "getCurrentFunctions": return 0L;
                        case "openDevice":
                        case "openAccessory": throw new HostServiceRegistry.AccessDenied("No attached USB device");
                        default: return HostServiceRegistry.UNHANDLED;
                    }
                });
        voice = HostServiceRegistry.registerLocalAidlService(VOICE, VOICE_AIDL, (p, m, a) -> {
            switch (m.getName()) {
                case "getActiveServiceComponentName": return null;
                case "notifyActivityEventChanged": return HostServiceRegistry.NO_OP; // No session to notify.
                case "isSessionRunning":
                case "activeServiceSupportsAssist":
                case "activeServiceSupportsLaunchFromKeyguard":
                case "showSessionForActiveService": return false;
                case "getReadScreenContextRequestState": return 2; // UNREQUESTABLE
                default: return HostServiceRegistry.UNHANDLED;
            }
        });
        HostServiceRegistry.registerLocalAidlService("network_management",
                "android.os.INetworkManagementService", (p, m, a) -> {
                    if ("isBandwidthControlEnabled".equals(m.getName())) return true;
                    // StrictMode.setVmPolicy always updates its own UID, even for ACCEPT.
                    // There is no guest netd packet inspection for LOG or REJECT.
                    if ("setUidCleartextNetworkPolicy".equals(m.getName())
                            && (int) a[0] == android.os.Process.myUid()) {
                        int policy = (int) a[1];
                        if (policy < 0 || policy > 2) throw new IllegalArgumentException("Invalid cleartext policy");
                        return policy == 0 ? null : HostServiceRegistry.partial(null);
                    }
                    // ConnectivityManager provides public network information. netd operations
                    // (including listInterfaces) require network-stack or system privileges.
                    throw new HostServiceRegistry.AccessDenied("Network management requires system privileges");
                });
        VirtualDeviceConfig.addReloadListener(HostDeviceServices::reload);
    }

    static void clear() {
        synchronized (batteries) { batteries.clear(); }
        listeners.clear();
    }

    private static Object construct(Class<?> type, Class<?>[] signature, Object... args) {
        try {
            Constructor<?> ctor = type.getDeclaredConstructor(signature);
            ctor.setAccessible(true);
            return ctor.newInstance(args);
        } catch (ReflectiveOperationException e) {
            throw new IllegalStateException("Cannot create " + type.getName(), e);
        }
    }

    public static Object create(Context context, String service) {
        try {
            switch (service) {
                case Context.RESTRICTIONS_SERVICE:
                    return HostServiceRegistry.createManager(context, service,
                            android.content.RestrictionsManager.class, "android.content.IRestrictionsManager");
                case Context.KEYGUARD_SERVICE:
                    return construct(KeyguardManager.class, new Class<?>[]{Context.class}, context);
                case Context.INPUT_SERVICE:
                    return construct(InputManager.class, new Class<?>[]{Context.class}, context);
                case Context.USB_SERVICE:
                    return HostServiceRegistry.createManager(context, service, UsbManager.class,
                            "android.hardware.usb.IUsbManager");
                case Context.SHORTCUT_SERVICE:
                    return HostServiceRegistry.createManager(context, service,
                            android.content.pm.ShortcutManager.class, HostShortcutService.INTERFACE);
                case Context.MEDIA_ROUTER_SERVICE:
                    return construct(android.media.MediaRouter.class, new Class<?>[]{Context.class}, context);
                case Context.BATTERY_SERVICE:
                    BatteryManager manager = (BatteryManager) construct(BatteryManager.class,
                            new Class<?>[]{Context.class, Class.forName(STATS), Class.forName(PROPERTIES)},
                            context, stats.queryLocalInterface(STATS), properties.queryLocalInterface(PROPERTIES));
                    synchronized (batteries) { batteries.put(manager, true); }
                    return manager;
                case VOICE:
                    return construct(Class.forName("android.app.voiceinteraction.VoiceInteractionManager"),
                            new Class<?>[]{Class.forName(VOICE_AIDL), Context.class},
                            voice.queryLocalInterface(VOICE_AIDL), context);
                default: return null;
            }
        } catch (ClassNotFoundException e) {
            throw new IllegalStateException("Missing framework service " + service, e);
        }
    }

    private static Object batteryState(PowerConfig power) throws ReflectiveOperationException {
        Class<?> type = Class.forName("android.os.BatteryState$Builder");
        Object builder = type.getConstructor().newInstance();
        // Android 17 exposes only level and status to unprivileged BatteryState clients.
        type.getMethod("setBatteryLevel", int.class).invoke(builder, power.level);
        type.getMethod("setBatteryStatus", int.class).invoke(builder, power.status());
        return type.getMethod("build").invoke(builder);
    }

    private static Object battery(Object proxy, Method method, Object[] args) throws Exception {
        PowerConfig power = VirtualDeviceConfig.get().power;
        switch (method.getName()) {
            case "getBatteryState": return batteryState(power);
            case "registerBatteryStateChangedListener":
                int filter = (Integer) args[0];
                if ((filter & ~3) != 0) throw new HostServiceRegistry.AccessDenied("BATTERY_STATS required");
                return listeners.putIfAbsent(args[1], filter) == null;
            case "unregisterBatteryStateChangedListener": return listeners.remove(args[0]) != null;
            case "getProperty":
                long value;
                switch ((Integer) args[0]) {
                    case BatteryManager.BATTERY_PROPERTY_CAPACITY: value = power.level; break;
                    case BatteryManager.BATTERY_PROPERTY_STATUS: value = power.status(); break;
                    case BatteryManager.BATTERY_PROPERTY_CHARGE_COUNTER: value = power.chargeUah(); break;
                    case BatteryManager.BATTERY_PROPERTY_ENERGY_COUNTER:
                        value = (long) power.chargeUah() * power.voltageMv; break;
                    default: return -1;  // BatteryManager translates to MIN_VALUE.
                }
                method.getParameterTypes()[1].getMethod("setLong", long.class).invoke(args[1], value);
                return 0;
            default: return HostServiceRegistry.UNHANDLED;
        }
    }

    public static Intent batteryIntent() {
        PowerConfig power = VirtualDeviceConfig.get().power;
        return new Intent(Intent.ACTION_BATTERY_CHANGED)
                .addFlags(Intent.FLAG_RECEIVER_REGISTERED_ONLY)
                .putExtra(BatteryManager.EXTRA_PRESENT, true)
                .putExtra(BatteryManager.EXTRA_LEVEL, power.level)
                .putExtra(BatteryManager.EXTRA_SCALE, 100)
                .putExtra(BatteryManager.EXTRA_STATUS, power.status())
                .putExtra(BatteryManager.EXTRA_HEALTH, BatteryManager.BATTERY_HEALTH_GOOD)
                .putExtra(BatteryManager.EXTRA_PLUGGED, power.plugged)
                .putExtra(BatteryManager.EXTRA_VOLTAGE, power.voltageMv)
                .putExtra(BatteryManager.EXTRA_TEMPERATURE, power.temperatureDeciC)
                .putExtra(BatteryManager.EXTRA_TECHNOLOGY, "Li-ion")
                .putExtra("charge_counter", power.chargeUah())
                .putExtra("battery_low", power.level <= 15 && power.plugged == 0);
    }

    private static void reload(Snapshot old, Snapshot current) {
        PowerConfig a = old.power, b = current.power;
        int changed = (a.level != b.level ? 1 : 0) | (a.status() != b.status() ? 2 : 0);
        if (changed != 0) {
            // AOSP caches BatteryState per manager. Invalidate before notifying app callbacks.
            try {
                Method reset = BatteryManager.class.getMethod("resetCacheForTest");
                synchronized (batteries) {
                    for (BatteryManager manager : batteries.keySet()) reset.invoke(manager);
                }
            } catch (ReflectiveOperationException e) {
                System.err.println("[Artlet][Battery] Cannot invalidate state cache: " + e);
            }
            listeners.forEach((listener, filter) -> {
                if ((filter & changed) == 0) return;
                try {
                    Object state = batteryState(b);
                    Class.forName("android.os.IBatteryStateListener")
                            .getMethod("onStateChanged", int.class, state.getClass())
                            .invoke(listener, changed & filter, state);
                } catch (ReflectiveOperationException e) {
                    listeners.remove(listener);
                }
            });
        }
        HostServiceRegistry.ActivityManagerBridge bridge = HostServiceRegistry.getActivityManagerBridge();
        Context context = bridge == null ? null : bridge.applicationContext();
        if (context == null) return;
        if ((a.plugged == 0) != (b.plugged == 0))
            context.sendBroadcast(new Intent(b.plugged != 0
                    ? Intent.ACTION_POWER_CONNECTED : Intent.ACTION_POWER_DISCONNECTED));
        if (changed != 0 || a.plugged != b.plugged || a.temperatureDeciC != b.temperatureDeciC
                || a.voltageMv != b.voltageMv || a.capacityMah != b.capacityMah)
            context.sendBroadcast(batteryIntent());
        if (a.powerSave != b.powerSave) context.sendBroadcast(new Intent(PowerManager.ACTION_POWER_SAVE_MODE_CHANGED));
        if (a.interactive != b.interactive)
            context.sendBroadcast(new Intent(b.interactive ? Intent.ACTION_SCREEN_ON : Intent.ACTION_SCREEN_OFF));
    }
}
