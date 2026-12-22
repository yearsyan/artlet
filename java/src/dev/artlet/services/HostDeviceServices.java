package dev.artlet.services;

import android.app.KeyguardManager;
import android.app.PendingIntent;
import android.content.Context;
import android.content.Intent;
import android.hardware.input.InputManager;
import android.hardware.usb.UsbManager;
import android.media.AudioAttributes;
import android.media.MediaMetadata;
import android.media.session.MediaController;
import android.media.session.MediaSessionManager;
import android.media.session.PlaybackState;
import android.net.nsd.NsdManager;
import android.os.BatteryManager;
import android.os.Binder;
import android.os.Bundle;
import android.os.IBinder;
import android.os.PowerManager;

import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.util.Collections;
import java.util.Map;
import java.util.WeakHashMap;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CopyOnWriteArrayList;

import dev.artlet.services.VirtualDeviceConfig.PowerConfig;
import dev.artlet.services.VirtualDeviceConfig.Snapshot;

/** Framework service clients backed exclusively by the current guest's device profile. */
public final class HostDeviceServices {
    public static final String VOICE = "voiceinteraction";
    private static final String VOICE_AIDL = "com.android.internal.app.IVoiceInteractionManagerService";
    private static final String STATS = "com.android.internal.app.IBatteryStats";
    private static final String PROPERTIES = "android.os.IBatteryPropertiesRegistrar";
    private static final String MEDIA_SESSION_AIDL = "android.media.session.ISessionManager";
    private static final Map<BatteryManager, Boolean> batteries = new WeakHashMap<>();
    private static final Map<Object, Integer> listeners = new ConcurrentHashMap<>();
    private static IBinder stats, properties, voice, mediaSession;
    private static Class<?> nfcManagerClass;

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
        HostServiceRegistry.registerLocalAidlService(Context.NSD_SERVICE,
                "android.net.nsd.INsdManager", (p, m, a) -> {
                    if ("connect".equals(m.getName()) && a != null && a.length >= 1) {
                        return createNsdConnector(m.getReturnType().getName(), a[0]);
                    }
                    return HostServiceRegistry.UNHANDLED;
                });
        initMediaServiceManager();
        initNfcServiceManager();
        mediaSession = HostServiceRegistry.registerLocalAidlService(Context.MEDIA_SESSION_SERVICE,
                MEDIA_SESSION_AIDL, (p, m, a) -> {
                    switch (m.getName()) {
                        case "createSession": {
                            String pkg = (a != null && a.length > 0 && a[0] instanceof String) ? (String) a[0] : "";
                            String tag = (a != null && a.length > 3 && a[3] instanceof String) ? (String) a[3] : "";
                            Bundle info = (a != null && a.length > 4 && a[4] instanceof Bundle) ? (Bundle) a[4] : null;
                            return new LocalMediaSession(pkg, tag, info).session;
                        }
                        case "getSessions": return Collections.emptyList();
                        case "getMediaKeyEventSession": return null;
                        case "getMediaKeyEventSessionPackageName": return "";
                        case "getSessionPolicies": return 0;
                        case "isGlobalPriorityActive":
                        case "hasCustomMediaKeyDispatcher":
                        case "hasCustomMediaSessionPolicyProvider":
                        case "isTrusted": return false;
                        case "addSessionsListener":
                        case "removeSessionsListener":
                        case "removeSessionsListenerForPackage":
                        case "addSession2TokensListener":
                        case "removeSession2TokensListener":
                        case "addOnMediaKeyEventDispatchedListener":
                        case "removeOnMediaKeyEventDispatchedListener":
                        case "addOnMediaKeyEventSessionChangedListener":
                        case "removeOnMediaKeyEventSessionChangedListener":
                        case "registerRemoteSessionCallback":
                        case "unregisterRemoteSessionCallback":
                        case "setOnMediaKeyListener":
                        case "setOnVolumeKeyLongPressListener":
                        case "dispatchMediaKeyEvent":
                        case "dispatchVolumeKeyEvent":
                        case "dispatchAdjustVolume":
                        case "expireTempEngagedSessions":
                            return HostServiceRegistry.NO_OP;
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
                case Context.NSD_SERVICE:
                    return HostServiceRegistry.createManager(context, service,
                            NsdManager.class, "android.net.nsd.INsdManager");
                case Context.MEDIA_SESSION_SERVICE:
                    return createMediaSessionManager(context);
                case Context.KEYGUARD_SERVICE:
                    return construct(KeyguardManager.class, new Class<?>[]{Context.class}, context);
                case Context.INPUT_SERVICE:
                    return construct(InputManager.class, new Class<?>[]{Context.class}, context);
                case Context.NFC_SERVICE:
                    return nfcManagerClass == null ? null :
                            construct(nfcManagerClass, new Class<?>[]{Context.class}, context);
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

    private static void initNfcServiceManager() throws ReflectiveOperationException {
        Class<?> initializer;
        try {
            initializer = Class.forName("android.nfc.NfcFrameworkInitializer");
        } catch (ClassNotFoundException e) {
            // Older Runtime Packs do not include framework-nfc.jar.
            return;
        }
        // Android checks the service registerer even on devices without NFC.
        // Leave the "nfc" binder absent so getDefaultAdapter(Context) returns null.
        if (initializer.getMethod("getNfcServiceManager").invoke(null) == null) {
            Class<?> manager = Class.forName("android.nfc.NfcServiceManager");
            initializer.getMethod("setNfcServiceManager", manager)
                    .invoke(null, manager.getConstructor().newInstance());
        }
        nfcManagerClass = Class.forName("android.nfc.NfcManager");
    }

    private static void initMediaServiceManager() {
        try {
            Class<?> initCls = Class.forName("android.media.MediaFrameworkPlatformInitializer");
            if (initCls.getMethod("getMediaServiceManager").invoke(null) == null) {
                Class<?> mgrCls = Class.forName("android.media.MediaServiceManager");
                Object mgr = mgrCls.getDeclaredConstructor().newInstance();
                initCls.getMethod("setMediaServiceManager", mgrCls).invoke(null, mgr);
            }
        } catch (Throwable ignored) {
            // Optional across Android API levels where MediaSessionManager queries ServiceManager directly.
        }
    }

    private static MediaSessionManager createMediaSessionManager(Context context) {
        try {
            Constructor<MediaSessionManager> ctor =
                    MediaSessionManager.class.getDeclaredConstructor(Context.class);
            ctor.setAccessible(true);
            return ctor.newInstance(context);
        } catch (InvocationTargetException e) {
            // Runtime Packs without framework-media.jar lack MediaCommunicationManager, which
            // MediaSessionManager.<init> casts at the end of construction. Allocate and populate
            // all standard fields directly when that optional APEX class is absent.
            if (!(e.getCause() instanceof NoClassDefFoundError)) {
                throw new IllegalStateException("Cannot create MediaSessionManager", e);
            }
        } catch (ReflectiveOperationException e) {
            throw new IllegalStateException("Cannot create MediaSessionManager", e);
        }
        try {
            Class<?> unsafeCls = Class.forName("sun.misc.Unsafe");
            Field uField = unsafeCls.getDeclaredField("theUnsafe");
            uField.setAccessible(true);
            Object unsafe = uField.get(null);
            MediaSessionManager mgr = (MediaSessionManager) unsafeCls
                    .getMethod("allocateInstance", Class.class)
                    .invoke(unsafe, MediaSessionManager.class);
            setField(mgr, "mContext", context);
            setField(mgr, "mService", mediaSession != null
                    ? mediaSession.queryLocalInterface(MEDIA_SESSION_AIDL) : null);
            setField(mgr, "mLock", new Object());
            setField(mgr, "mListeners", new android.util.ArrayMap<>());
            setField(mgr, "mSession2TokensListeners", new android.util.ArrayMap<>());
            setField(mgr, "mOnMediaKeyEventDispatchedListeners", new CopyOnWriteArrayList<>());
            setField(mgr, "mMediaKeyEventSessionChangedCallbacks", new CopyOnWriteArrayList<>());
            setField(mgr, "mRemoteSessionCallbacks", new CopyOnWriteArrayList<>());
            setField(mgr, "mCurMediaKeyEventSessionPackage", "");
            initInnerStubField(mgr, "mOnMediaKeyEventDispatchedListenerStub",
                    "android.media.session.MediaSessionManager$OnMediaKeyEventDispatchedListenerStub");
            initInnerStubField(mgr, "mOnMediaKeyEventSessionChangedListenerStub",
                    "android.media.session.MediaSessionManager$OnMediaKeyEventSessionChangedListenerStub");
            initInnerStubField(mgr, "mRemoteSessionCallbackStub",
                    "android.media.session.MediaSessionManager$RemoteSessionCallbackStub");
            return mgr;
        } catch (ReflectiveOperationException e) {
            throw new IllegalStateException("Cannot allocate MediaSessionManager", e);
        }
    }

    private static void setField(Object target, String name, Object value) {
        try {
            Field f = target.getClass().getDeclaredField(name);
            f.setAccessible(true);
            f.set(target, value);
        } catch (ReflectiveOperationException ignored) {
            // Optional across Android API levels.
        }
    }

    private static void initInnerStubField(MediaSessionManager mgr, String fieldName, String className) {
        try {
            Class<?> cls = Class.forName(className);
            for (Constructor<?> c : cls.getDeclaredConstructors()) {
                Class<?>[] pt = c.getParameterTypes();
                if (pt.length >= 1 && pt[0] == MediaSessionManager.class) {
                    c.setAccessible(true);
                    Object[] args = new Object[pt.length];
                    args[0] = mgr;
                    setField(mgr, fieldName, c.newInstance(args));
                    return;
                }
            }
        } catch (ReflectiveOperationException ignored) {
            // Optional across Android API levels.
        }
    }

    private static Object createNsdConnector(String connectorIface, Object callback) throws Exception {
        return HostServiceRegistry.createLocalAidlInterface(connectorIface, (p, m, a) -> {
            switch (m.getName()) {
                case "startDaemon":
                case "registerOffloadEngine":
                case "unregisterOffloadEngine":
                case "injectOffloadEngineResponse":
                case "checkPermissionForService":
                    return HostServiceRegistry.NO_OP;
                case "discoverServices":
                    if (a != null && a.length >= 2) {
                        notifyNsdCallback(callback, "onDiscoverServicesStarted", a[0], a[1]);
                    }
                    return null;
                case "stopDiscovery":
                    if (a != null && a.length >= 1) {
                        notifyNsdCallback(callback, "onStopDiscoverySucceeded", a[0]);
                    }
                    return null;
                case "registerService":
                    if (a != null && a.length >= 1) {
                        notifyNsdCallback(callback, "onRegisterServiceFailed",
                                a[0], NsdManager.FAILURE_INTERNAL_ERROR);
                    }
                    return null;
                case "unregisterService":
                    if (a != null && a.length >= 1) {
                        notifyNsdCallback(callback, "onUnregisterServiceSucceeded", a[0]);
                    }
                    return null;
                case "resolveService":
                    if (a != null && a.length >= 1) {
                        notifyNsdCallback(callback, "onResolveServiceFailed",
                                a[0], NsdManager.FAILURE_INTERNAL_ERROR);
                    }
                    return null;
                case "stopResolution":
                    if (a != null && a.length >= 1) {
                        notifyNsdCallback(callback, "onStopResolutionSucceeded", a[0]);
                    }
                    return null;
                case "registerServiceInfoCallback":
                case "registerServiceInfoCallbackWithRequest":
                    if (a != null && a.length >= 1) {
                        notifyNsdCallback(callback, "onServiceInfoCallbackRegistered", a[0]);
                    }
                    return null;
                case "unregisterServiceInfoCallback":
                    if (a != null && a.length >= 1) {
                        notifyNsdCallback(callback, "onServiceInfoCallbackUnregistered", a[0]);
                    }
                    return null;
                default:
                    return HostServiceRegistry.UNHANDLED;
            }
        });
    }

    private static void notifyNsdCallback(Object callback, String methodName, Object... args) {
        if (callback == null) return;
        for (Method cm : callback.getClass().getMethods()) {
            if (cm.getName().equals(methodName) && cm.getParameterCount() == args.length) {
                try {
                    cm.setAccessible(true);
                    cm.invoke(callback, args);
                } catch (Throwable ignored) {
                    // Best-effort local NSD callback delivery.
                }
                return;
            }
        }
    }

    private static final class LocalMediaSession {
        final String packageName;
        final String tag;
        final Bundle sessionInfo;
        final Binder queueBinder = new Binder();
        final Object controller;
        final Object session;

        volatile long flags;
        volatile int ratingType;
        volatile PlaybackState playbackState;
        volatile MediaMetadata metadata;
        volatile Bundle extras;
        volatile CharSequence queueTitle;
        volatile PendingIntent launchPendingIntent;
        volatile AudioAttributes audioAttributes = new AudioAttributes.Builder()
                .setUsage(AudioAttributes.USAGE_MEDIA)
                .build();
        volatile int playbackType = MediaController.PlaybackInfo.PLAYBACK_TYPE_LOCAL;
        volatile int volumeControl;
        volatile int maxVolume = 15;
        volatile int currentVolume = 10;
        volatile String volumeControlId;

        LocalMediaSession(String packageName, String tag, Bundle sessionInfo) throws Exception {
            this.packageName = packageName != null ? packageName : "";
            this.tag = tag != null ? tag : "";
            this.sessionInfo = sessionInfo != null ? new Bundle(sessionInfo) : new Bundle();
            this.controller = HostServiceRegistry.createLocalAidlInterface(
                    "android.media.session.ISessionController", this::handleController);
            this.session = HostServiceRegistry.createLocalAidlInterface(
                    "android.media.session.ISession", this::handleSession);
        }

        private Object handleSession(Object proxy, Method method, Object[] args) {
            switch (method.getName()) {
                case "getController": return controller;
                case "getBinderForSetQueue": return queueBinder;
                case "setFlags":
                    if (args != null && args.length > 0 && args[0] instanceof Number) {
                        flags = ((Number) args[0]).longValue();
                    }
                    return null;
                case "setPlaybackState":
                    playbackState = (args != null && args.length > 0) ? (PlaybackState) args[0] : null;
                    return null;
                case "setMetadata":
                    metadata = (args != null && args.length > 0) ? (MediaMetadata) args[0] : null;
                    return null;
                case "setExtras":
                    extras = (args != null && args.length > 0 && args[0] instanceof Bundle)
                            ? new Bundle((Bundle) args[0]) : null;
                    return null;
                case "setQueueTitle":
                    queueTitle = (args != null && args.length > 0) ? (CharSequence) args[0] : null;
                    return null;
                case "setRatingType":
                    if (args != null && args.length > 0 && args[0] instanceof Integer) {
                        ratingType = (Integer) args[0];
                    }
                    return null;
                case "setLaunchPendingIntent":
                    launchPendingIntent = (args != null && args.length > 0) ? (PendingIntent) args[0] : null;
                    return null;
                case "setPlaybackToLocal":
                    playbackType = MediaController.PlaybackInfo.PLAYBACK_TYPE_LOCAL;
                    if (args != null && args.length > 0 && args[0] instanceof AudioAttributes) {
                        audioAttributes = (AudioAttributes) args[0];
                    }
                    return null;
                case "setPlaybackToRemote":
                    playbackType = MediaController.PlaybackInfo.PLAYBACK_TYPE_REMOTE;
                    if (args != null && args.length >= 2) {
                        if (args[0] instanceof Integer) volumeControl = (Integer) args[0];
                        if (args[1] instanceof Integer) maxVolume = (Integer) args[1];
                        if (args.length > 2 && args[2] instanceof String) volumeControlId = (String) args[2];
                    }
                    return null;
                case "setCurrentVolume":
                    if (args != null && args.length > 0 && args[0] instanceof Integer) {
                        currentVolume = (Integer) args[0];
                    }
                    return null;
                case "setActive":
                case "sendEvent":
                case "resetQueue":
                case "setMediaButtonReceiver":
                case "setMediaButtonBroadcastReceiver":
                case "destroySession":
                    return HostServiceRegistry.NO_OP;
                default:
                    return HostServiceRegistry.UNHANDLED;
            }
        }

        private Object handleController(Object proxy, Method method, Object[] args) {
            switch (method.getName()) {
                case "getPackageName": return packageName;
                case "getTag": return tag;
                case "getSessionInfo": return new Bundle(sessionInfo);
                case "getFlags": return flags;
                case "getPlaybackState": return playbackState;
                case "getMetadata": return metadata;
                case "getExtras": return extras != null ? new Bundle(extras) : null;
                case "getQueue": return null;
                case "getQueueTitle": return queueTitle;
                case "getRatingType": return ratingType;
                case "getLaunchPendingIntent": return launchPendingIntent;
                case "getVolumeAttributes": return createPlaybackInfo();
                case "isTransportControlEnabled": return true;
                case "sendMediaButton": return false;
                case "registerCallback":
                case "unregisterCallback":
                case "sendCommand":
                case "prepare":
                case "prepareFromMediaId":
                case "prepareFromSearch":
                case "prepareFromUri":
                case "play":
                case "playFromMediaId":
                case "playFromSearch":
                case "playFromUri":
                case "skipToQueueItem":
                case "pause":
                case "stop":
                case "next":
                case "previous":
                case "fastForward":
                case "rewind":
                case "seekTo":
                case "rate":
                case "setPlaybackSpeed":
                case "sendCustomAction":
                case "adjustVolume":
                case "setVolumeTo":
                    return HostServiceRegistry.NO_OP;
                default:
                    return HostServiceRegistry.UNHANDLED;
            }
        }

        private Object createPlaybackInfo() {
            try {
                Constructor<?> ctor = MediaController.PlaybackInfo.class.getDeclaredConstructor(
                        int.class, int.class, int.class, int.class, AudioAttributes.class, String.class);
                ctor.setAccessible(true);
                return ctor.newInstance(playbackType, volumeControl, maxVolume,
                        currentVolume, audioAttributes, volumeControlId);
            } catch (ReflectiveOperationException e) {
                return null;
            }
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
