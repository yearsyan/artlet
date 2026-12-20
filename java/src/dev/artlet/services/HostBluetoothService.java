package dev.artlet.services;

import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothDevice;
import android.content.Context;
import android.content.Intent;
import android.os.IBinder;

import java.lang.reflect.Constructor;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CopyOnWriteArrayList;

import static dev.artlet.services.HostServiceRegistry.NO_OP;
import static dev.artlet.services.HostServiceRegistry.UNHANDLED;

/**
 * In-process android.bluetooth.IBluetoothManager + android.bluetooth.IBluetooth backed
 * exclusively by VirtualDeviceConfig. Never touches host Bluetooth hardware; defaults to
 * powered OFF (STATE_OFF) with empty bonded devices when unconfigured.
 */
public final class HostBluetoothService {
    private static final String BLUETOOTH_MANAGER_SERVICE = "bluetooth_manager";
    private static final int STATUS_SUCCESS = 0;
    private static final int CLASS_UNCATEGORIZED = 0x001F00;

    private static volatile IBinder sBluetoothBinder;
    private static volatile Boolean sEnabledOverride = null;
    private static volatile String sNameOverride = null;
    private static volatile Integer sScanModeOverride = null;
    private static volatile boolean sDiscovering = false;
    private static final CopyOnWriteArrayList<Object> sManagerCallbacks = new CopyOnWriteArrayList<>();
    private static final ConcurrentHashMap<String, String> sAliasOverrides = new ConcurrentHashMap<>();

    private HostBluetoothService() {}

    public static void install(DeviceState state) throws Exception {
        sEnabledOverride = null;
        sNameOverride = null;
        sScanModeOverride = null;
        sDiscovering = false;
        sManagerCallbacks.clear();
        sAliasOverrides.clear();

        ensureBluetoothServiceManagerInitialized();

        sBluetoothBinder = HostServiceRegistry.createLocalAidlBinder(
                "android.bluetooth.IBluetooth", HostBluetoothService::invokeBluetooth);
        if (cfg().supported) {
            HostServiceRegistry.registerLocalAidlService(
                    BLUETOOTH_MANAGER_SERVICE,
                    "android.bluetooth.IBluetoothManager",
                    HostBluetoothService::invokeManager);
        }
        VirtualDeviceConfig.addReloadListener(HostBluetoothService::onConfigReloaded);
    }

    public static void clear() {
        sEnabledOverride = null;
        sNameOverride = null;
        sScanModeOverride = null;
        sDiscovering = false;
        sManagerCallbacks.clear();
        sAliasOverrides.clear();
        sBluetoothBinder = null;
    }

    private static void ensureBluetoothServiceManagerInitialized() throws Exception {
        Class<?> initCls = Class.forName("android.bluetooth.BluetoothFrameworkInitializer");
        Method getter = initCls.getMethod("getBluetoothServiceManager");
        if (getter.invoke(null) != null) {
            return;
        }
        Class<?> smCls = Class.forName("android.os.BluetoothServiceManager");
        Constructor<?> ctor = smCls.getDeclaredConstructor();
        ctor.setAccessible(true);
        Object sm = ctor.newInstance();
        Method setter = initCls.getMethod("setBluetoothServiceManager", smCls);
        setter.invoke(null, sm);
    }

    private static VirtualDeviceConfig.BluetoothConfig cfg() {
        return VirtualDeviceConfig.get().bluetooth;
    }

    private static boolean isEffectivelyEnabled(VirtualDeviceConfig.BluetoothConfig c) {
        if (!c.supported) return false;
        Boolean ov = sEnabledOverride;
        return ov != null ? ov : c.enabled;
    }

    private static int effectiveState(VirtualDeviceConfig.BluetoothConfig c) {
        return isEffectivelyEnabled(c) ? BluetoothAdapter.STATE_ON : BluetoothAdapter.STATE_OFF;
    }

    private static void onConfigReloaded(VirtualDeviceConfig.Snapshot prev,
                                         VirtualDeviceConfig.Snapshot next) {
        boolean wasEnabled = isEffectivelyEnabled(prev.bluetooth);
        sEnabledOverride = null;
        sNameOverride = null;
        sScanModeOverride = null;
        sDiscovering = false;
        sAliasOverrides.clear();

        boolean nowEnabled = isEffectivelyEnabled(next.bluetooth);
        if (!wasEnabled && nowEnabled) {
            notifyBluetoothUp();
            broadcastStateChanged(BluetoothAdapter.STATE_OFF, BluetoothAdapter.STATE_ON);
        } else if (wasEnabled && !nowEnabled) {
            notifyBluetoothDown();
            broadcastStateChanged(BluetoothAdapter.STATE_ON, BluetoothAdapter.STATE_OFF);
        }
    }

    static Object invokeManager(Object proxy, Method method, Object[] args) throws Throwable {
        String name = method.getName();
        VirtualDeviceConfig.BluetoothConfig c = cfg();
        boolean enabled = isEffectivelyEnabled(c);

        switch (name) {
            case "registerAdapter": {
                Object cb = (args != null && args.length >= 1) ? args[0] : null;
                if (cb != null) {
                    sManagerCallbacks.addIfAbsent(cb);
                }
                return enabled ? sBluetoothBinder : null;
            }

            case "unregisterAdapter": {
                Object cb = (args != null && args.length >= 1) ? args[0] : null;
                if (cb != null) {
                    sManagerCallbacks.remove(cb);
                }
                return null;
            }

            case "getState":
                return effectiveState(c);

            case "getName":
                return sNameOverride != null ? sNameOverride : c.name;

            case "setName": {
                String newName = (args != null && args.length >= 1 && args[0] instanceof String)
                        ? (String) args[0] : null;
                if (newName != null && !newName.isEmpty()) {
                    sNameOverride = newName;
                    broadcastNameChanged(newName);
                }
                return null;
            }

            case "getAddress":
                return c.address;

            case "enable":
            case "enableNoAutoConnect": {
                if (!c.supported) return Boolean.FALSE;
                if (!enabled) {
                    sEnabledOverride = Boolean.TRUE;
                    notifyBluetoothUp();
                    broadcastStateChanged(BluetoothAdapter.STATE_OFF, BluetoothAdapter.STATE_ON);
                }
                return Boolean.TRUE;
            }

            case "disable": {
                if (!c.supported) return Boolean.FALSE;
                if (enabled) {
                    sEnabledOverride = Boolean.FALSE;
                    sDiscovering = false;
                    notifyBluetoothDown();
                    broadcastStateChanged(BluetoothAdapter.STATE_ON, BluetoothAdapter.STATE_OFF);
                }
                return Boolean.TRUE;
            }

            case "isBleScanAvailable":
                return c.supported && c.bleSupported && enabled;

            case "enableBle":
            case "disableBle":
                return c.supported && c.bleSupported;

            case "isAutoOnSupported":
            case "isAutoOnEnabled":
            case "factoryReset":
                return Boolean.FALSE;

            case "getBtHciSnoopLogMode":
                return 0;

            case "setAutoOnEnabled":
            case "setBtHciSnoopLogMode":
                return NO_OP;

            default:
                return UNHANDLED;
        }
    }

    static Object invokeBluetooth(Object proxy, Method method, Object[] args) throws Throwable {
        String name = method.getName();
        VirtualDeviceConfig.BluetoothConfig c = cfg();
        boolean enabled = isEffectivelyEnabled(c);

        switch (name) {
            case "getBondedDevices": {
                if (!enabled || c.bondedDevices.isEmpty()) {
                    return Collections.emptyList();
                }
                List<BluetoothDevice> list = new ArrayList<>(c.bondedDevices.size());
                for (VirtualDeviceConfig.BondedDevice bd : c.bondedDevices) {
                    BluetoothDevice dev = createBluetoothDevice(bd.address);
                    if (dev != null) {
                        list.add(dev);
                    }
                }
                return list;
            }

            case "getBondState": {
                if (!enabled) return BluetoothDevice.BOND_NONE;
                VirtualDeviceConfig.BondedDevice bd = findBonded(c, firstDevice(args));
                return bd != null ? BluetoothDevice.BOND_BONDED : BluetoothDevice.BOND_NONE;
            }

            case "getRemoteName": {
                VirtualDeviceConfig.BondedDevice bd = findBonded(c, firstDevice(args));
                return bd != null ? bd.name : null;
            }

            case "getRemoteAlias": {
                BluetoothDevice dev = firstDevice(args);
                if (dev != null && dev.getAddress() != null) {
                    String ov = sAliasOverrides.get(dev.getAddress().toUpperCase(Locale.ROOT));
                    if (ov != null) return ov;
                }
                VirtualDeviceConfig.BondedDevice bd = findBonded(c, dev);
                return bd != null ? bd.alias : null;
            }

            case "setRemoteAlias": {
                BluetoothDevice dev = firstDevice(args);
                String alias = (args != null && args.length >= 2 && args[1] instanceof String)
                        ? (String) args[1] : null;
                if (dev != null && dev.getAddress() != null && alias != null) {
                    sAliasOverrides.put(dev.getAddress().toUpperCase(Locale.ROOT), alias);
                }
                return STATUS_SUCCESS;
            }

            case "getRemoteType": {
                VirtualDeviceConfig.BondedDevice bd = findBonded(c, firstDevice(args));
                return bd != null ? bd.type : BluetoothDevice.DEVICE_TYPE_UNKNOWN;
            }

            case "getRemoteClass": {
                VirtualDeviceConfig.BondedDevice bd = findBonded(c, firstDevice(args));
                return bd != null ? bd.deviceClass : CLASS_UNCATEGORIZED;
            }

            case "getRemoteUuids":
            case "getUuids":
                return Collections.emptyList();

            case "getScanMode":
                if (!enabled) return BluetoothAdapter.SCAN_MODE_NONE;
                return sScanModeOverride != null ? sScanModeOverride : c.scanMode;

            case "setScanMode": {
                if (args != null && args.length >= 1 && args[0] instanceof Integer) {
                    sScanModeOverride = (Integer) args[0];
                }
                return STATUS_SUCCESS;
            }

            case "getDiscoverableTimeout":
                return 120_000L;

            case "setDiscoverableTimeout":
                return STATUS_SUCCESS;

            case "isDiscovering":
                return enabled && sDiscovering;

            case "startDiscovery": {
                if (!enabled) return Boolean.FALSE;
                sDiscovering = true;
                broadcastAction(BluetoothAdapter.ACTION_DISCOVERY_STARTED);
                return Boolean.TRUE;
            }

            case "cancelDiscovery": {
                if (sDiscovering) {
                    sDiscovering = false;
                    broadcastAction(BluetoothAdapter.ACTION_DISCOVERY_FINISHED);
                }
                return Boolean.TRUE;
            }

            case "getDiscoveryEndMillis":
                return (enabled && sDiscovering) ? (System.currentTimeMillis() + 12_000L) : -1L;

            case "getAdapterConnectionState":
            case "getProfileConnectionState":
            case "getConnectionState":
                return BluetoothAdapter.STATE_DISCONNECTED;

            case "getSupportedProfiles":
                return new int[0];

            case "isMultiAdvertisementSupported":
                return c.supported && c.bleSupported;

            case "getLeMaximumAdvertisingDataLength":
                return (c.supported && c.bleSupported) ? 31 : 0;

            case "getNameLengthForAdvertise":
                return 26;

            case "isOffloadedFilteringSupported":
            case "isOffloadedScanBatchingSupported":
            case "isLe2MPhySupported":
            case "isLeCodedPhySupported":
            case "isLeExtendedAdvertisingSupported":
            case "isLePeriodicAdvertisingSupported":
            case "isActivityAndEnergyReportingSupported":
            case "isLeHighDataThroughputPhySupported":
            case "isLeAudioSupported":
            case "isLeAudioBroadcastSourceSupported":
            case "isLeAudioBroadcastAssistantSupported":
            case "isAdapterSuspendSupported":
            case "fetchRemoteUuids":
            case "fetchRemoteUuidsWithSdp":
                return Boolean.FALSE;

            case "getBluetoothGatt":
            case "getBluetoothScan":
                return null;

            default:
                return UNHANDLED;
        }
    }

    private static BluetoothDevice firstDevice(Object[] args) {
        if (args != null && args.length >= 1 && args[0] instanceof BluetoothDevice) {
            return (BluetoothDevice) args[0];
        }
        return null;
    }

    private static VirtualDeviceConfig.BondedDevice findBonded(VirtualDeviceConfig.BluetoothConfig c,
                                                               BluetoothDevice dev) {
        if (dev == null) return null;
        String addr = dev.getAddress();
        if (addr == null) return null;
        String upper = addr.toUpperCase(Locale.ROOT);
        for (VirtualDeviceConfig.BondedDevice bd : c.bondedDevices) {
            if (upper.equals(bd.address)) {
                return bd;
            }
        }
        return null;
    }

    private static BluetoothDevice createBluetoothDevice(String address) {
        try {
            Constructor<BluetoothDevice> ctor = BluetoothDevice.class.getDeclaredConstructor(String.class);
            ctor.setAccessible(true);
            return ctor.newInstance(address);
        } catch (Throwable t) {
            System.err.println("[Artlet][Bluetooth] Failed to construct BluetoothDevice(" + address + "): " + t);
            return null;
        }
    }

    private static void notifyBluetoothUp() {
        IBinder binder = sBluetoothBinder;
        for (Object cb : sManagerCallbacks) {
            if (cb == null) continue;
            try {
                Method up = cb.getClass().getMethod("onBluetoothServiceUp", IBinder.class);
                up.setAccessible(true);
                up.invoke(cb, binder);
            } catch (Throwable ignored) {
                // Best-effort callback.
            }
            try {
                Method on = cb.getClass().getMethod("onBluetoothOn");
                on.setAccessible(true);
                on.invoke(cb);
            } catch (Throwable ignored) {
                // Best-effort callback.
            }
        }
    }

    private static void notifyBluetoothDown() {
        for (Object cb : sManagerCallbacks) {
            if (cb == null) continue;
            try {
                Method off = cb.getClass().getMethod("onBluetoothOff");
                off.setAccessible(true);
                off.invoke(cb);
            } catch (Throwable ignored) {
                // Best-effort callback.
            }
            try {
                Method down = cb.getClass().getMethod("onBluetoothServiceDown");
                down.setAccessible(true);
                down.invoke(cb);
            } catch (Throwable ignored) {
                // Best-effort callback.
            }
        }
    }

    private static Context appContext() {
        HostServiceRegistry.ActivityManagerBridge am = HostServiceRegistry.getActivityManagerBridge();
        return am != null ? am.applicationContext() : null;
    }

    private static void broadcastStateChanged(int prevState, int newState) {
        Context ctx = appContext();
        if (ctx == null) return;
        Intent intent = new Intent(BluetoothAdapter.ACTION_STATE_CHANGED);
        intent.putExtra(BluetoothAdapter.EXTRA_PREVIOUS_STATE, prevState);
        intent.putExtra(BluetoothAdapter.EXTRA_STATE, newState);
        ctx.sendBroadcast(intent);
    }

    private static void broadcastNameChanged(String newName) {
        Context ctx = appContext();
        if (ctx == null) return;
        Intent intent = new Intent(BluetoothAdapter.ACTION_LOCAL_NAME_CHANGED);
        intent.putExtra(BluetoothAdapter.EXTRA_LOCAL_NAME, newName);
        ctx.sendBroadcast(intent);
    }

    private static void broadcastAction(String action) {
        Context ctx = appContext();
        if (ctx == null) return;
        ctx.sendBroadcast(new Intent(action));
    }
}
