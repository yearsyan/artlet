package dev.artlet.services;

import android.content.Context;
import android.content.Intent;
import android.net.DhcpInfo;
import android.net.Network;
import android.net.wifi.ScanResult;
import android.net.wifi.SupplicantState;
import android.net.wifi.WifiInfo;
import android.net.wifi.WifiManager;
import android.os.SystemClock;

import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.net.InetAddress;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.concurrent.CopyOnWriteArrayList;

import static dev.artlet.services.HostServiceRegistry.NO_OP;
import static dev.artlet.services.HostServiceRegistry.UNHANDLED;

/**
 * In-process android.net.wifi.IWifiManager backed exclusively by VirtualDeviceConfig.
 * Never touches host Wi-Fi hardware; defaults to disabled/disconnected when unconfigured.
 */
public final class HostWifiService {
    private static final int WIFI_AP_STATE_DISABLED = 11;

    private static volatile Boolean sEnabledOverride = null;
    private static final CopyOnWriteArrayList<Object> sScanCallbacks = new CopyOnWriteArrayList<>();

    private HostWifiService() {}

    public static void install(DeviceState state) throws Exception {
        sEnabledOverride = null;
        sScanCallbacks.clear();
        HostServiceRegistry.registerLocalAidlService(
                Context.WIFI_SERVICE, "android.net.wifi.IWifiManager", HostWifiService::invoke);
        VirtualDeviceConfig.addReloadListener(HostWifiService::onConfigReloaded);
    }

    public static void clear() {
        sEnabledOverride = null;
        sScanCallbacks.clear();
    }

    private static VirtualDeviceConfig.WifiConfig cfg() {
        return VirtualDeviceConfig.get().wifi;
    }

    private static boolean isEffectivelyEnabled(VirtualDeviceConfig.WifiConfig c) {
        if (!c.supported) return false;
        Boolean ov = sEnabledOverride;
        return ov != null ? ov : c.enabled;
    }

    private static void onConfigReloaded(VirtualDeviceConfig.Snapshot prev,
                                         VirtualDeviceConfig.Snapshot next) {
        boolean wasEnabled = isEffectivelyEnabled(prev.wifi);
        boolean wasConnected = wasEnabled && prev.wifi.connected;
        String prevSsid = prev.wifi.ssid;
        sEnabledOverride = null;

        boolean nowEnabled = isEffectivelyEnabled(next.wifi);
        boolean nowConnected = nowEnabled && next.wifi.connected;

        if (wasEnabled != nowEnabled) {
            broadcastWifiStateChanged(
                    wasEnabled ? WifiManager.WIFI_STATE_ENABLED : WifiManager.WIFI_STATE_DISABLED,
                    nowEnabled ? WifiManager.WIFI_STATE_ENABLED : WifiManager.WIFI_STATE_DISABLED);
        }
        if (wasConnected != nowConnected || (nowConnected && !next.wifi.ssid.equals(prevSsid))) {
            broadcastNetworkStateChanged(next.wifi, nowConnected);
        }
        if (nowEnabled && !next.wifi.scanResults.isEmpty()) {
            broadcastScanResultsAvailable();
            notifyScanCallbacks();
        }
    }

    static Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
        String name = method.getName();
        VirtualDeviceConfig.WifiConfig c = cfg();
        boolean enabled = isEffectivelyEnabled(c);
        boolean connected = enabled && c.connected;

        switch (name) {
            case "getWifiEnabledState":
                return enabled ? WifiManager.WIFI_STATE_ENABLED : WifiManager.WIFI_STATE_DISABLED;

            case "setWifiEnabled": {
                if (!c.supported) return Boolean.FALSE;
                boolean target = args != null && args.length >= 2 && Boolean.TRUE.equals(args[1]);
                if (args != null && args.length == 1 && args[0] instanceof Boolean) {
                    target = (Boolean) args[0];
                }
                int prevState = enabled ? WifiManager.WIFI_STATE_ENABLED : WifiManager.WIFI_STATE_DISABLED;
                int newState = target ? WifiManager.WIFI_STATE_ENABLED : WifiManager.WIFI_STATE_DISABLED;
                sEnabledOverride = target;
                if (prevState != newState) {
                    broadcastWifiStateChanged(prevState, newState);
                }
                return Boolean.TRUE;
            }

            case "getConnectionInfo":
                return buildWifiInfo(c, connected);

            case "getDhcpInfo":
                return buildDhcpInfo(c, connected);

            case "getScanResults": {
                List<ScanResult> list = enabled ? buildScanResults(c) : Collections.emptyList();
                return wrapParceledListSlice(method.getReturnType(), list);
            }

            case "getConfiguredNetworks":
            case "getPrivilegedConfiguredNetworks":
                return wrapParceledListSlice(method.getReturnType(), Collections.emptyList());

            case "startScan": {
                if (!enabled) return Boolean.FALSE;
                broadcastScanResultsAvailable();
                notifyScanCallbacks();
                return Boolean.TRUE;
            }

            case "registerScanResultsCallback":
                if (args != null && args.length >= 1 && args[0] != null) {
                    sScanCallbacks.addIfAbsent(args[0]);
                }
                return null;

            case "unregisterScanResultsCallback":
                if (args != null && args.length >= 1 && args[0] != null) {
                    sScanCallbacks.remove(args[0]);
                }
                return null;

            case "is5GHzBandSupported":
                return c.supported && c.band5GHz;

            case "is6GHzBandSupported":
                return c.supported && c.band6GHz;

            case "isWifiStandardSupported": {
                if (!c.supported) return Boolean.FALSE;
                int std = (args != null && args.length >= 1 && args[0] instanceof Integer)
                        ? (Integer) args[0] : 0;
                // WIFI_STANDARD_LEGACY=1, 11N=4, 11AC=5, 11AX=6, 11AD=7, 11BE=8
                if (std == 1 || std == 4) return Boolean.TRUE;
                if (std == 5) return c.band5GHz;
                if (std == 6 || std == 8) return c.band6GHz;
                return Boolean.FALSE;
            }

            case "getCountryCode":
                return c.countryCode;

            case "getFactoryMacAddresses":
                return c.supported ? new String[]{c.macAddress} : new String[0];

            case "calculateSignalLevel": {
                int rssi = (args != null && args.length >= 1 && args[0] instanceof Integer)
                        ? (Integer) args[0] : -127;
                return calculateSignalLevel(rssi);
            }

            case "getWifiApEnabledState":
                return WIFI_AP_STATE_DISABLED;

            case "getCurrentNetwork":
                return connected ? createNetwork(100) : null;

            case "getVerboseLoggingLevel":
                return 0;

            case "isWifiPasspointEnabled":
            case "isScanAlwaysAvailable":
            case "isMulticastEnabled":
            case "isP2pSupported":
            case "isTdlsSupported":
            case "isEnhancedPowerReportingSupported":
            case "isEasyConnectSupported":
            case "isStaApConcurrencySupported":
                return Boolean.FALSE;

            case "acquireWifiLock":
            case "releaseWifiLock":
            case "updateWifiLockWorkSource":
            case "acquireMulticastLock":
            case "releaseMulticastLock":
                if (method.getReturnType() == boolean.class) return Boolean.TRUE;
                return NO_OP;

            default:
                return UNHANDLED;
        }
    }

    private static int calculateSignalLevel(int rssi) {
        if (rssi <= -88) return 0;
        if (rssi >= -55) return 4;
        float inputRange = (-55) - (-88);
        return (int) (((rssi - (-88)) * 4.0f) / inputRange);
    }

    private static WifiInfo buildWifiInfo(VirtualDeviceConfig.WifiConfig c, boolean connected) {
        try {
            Constructor<WifiInfo> ctor = WifiInfo.class.getDeclaredConstructor();
            ctor.setAccessible(true);
            WifiInfo info = ctor.newInstance();
            invokeSetter(info, "setMacAddress", String.class, c.macAddress);
            if (connected) {
                Object wifiSsid = createWifiSsid(c.ssid);
                if (wifiSsid != null) {
                    invokeSetter(info, "setSSID", wifiSsid.getClass(), wifiSsid);
                }
                invokeSetter(info, "setBSSID", String.class, c.bssid);
                invokeSetter(info, "setRssi", int.class, c.rssi);
                invokeSetter(info, "setLinkSpeed", int.class, c.linkSpeedMbps);
                invokeSetter(info, "setTxLinkSpeedMbps", int.class, c.linkSpeedMbps);
                invokeSetter(info, "setRxLinkSpeedMbps", int.class, c.linkSpeedMbps);
                invokeSetter(info, "setFrequency", int.class, c.frequencyMhz);
                invokeSetter(info, "setNetworkId", int.class, 1);
                invokeSetter(info, "setSupplicantState", SupplicantState.class, SupplicantState.COMPLETED);
                invokeSetter(info, "setWifiStandard", int.class, c.frequencyMhz >= 5000 ? 5 : 4);
                InetAddress addr = parseIpv4Address(c.ip);
                if (addr != null) {
                    invokeSetter(info, "setInetAddress", InetAddress.class, addr);
                }
            } else {
                invokeSetter(info, "setBSSID", String.class, "02:00:00:00:00:00");
                invokeSetter(info, "setRssi", int.class, -127);
                invokeSetter(info, "setLinkSpeed", int.class, -1);
                invokeSetter(info, "setFrequency", int.class, -1);
                invokeSetter(info, "setNetworkId", int.class, -1);
                invokeSetter(info, "setSupplicantState", SupplicantState.class, SupplicantState.DISCONNECTED);
            }
            return info;
        } catch (Throwable t) {
            throw new IllegalStateException("Failed to build WifiInfo", t);
        }
    }

    private static DhcpInfo buildDhcpInfo(VirtualDeviceConfig.WifiConfig c, boolean connected) {
        DhcpInfo dhcp = new DhcpInfo();
        if (connected) {
            dhcp.ipAddress = parseIpv4IntLE(c.ip);
            dhcp.gateway = parseIpv4IntLE(c.gateway);
            dhcp.netmask = parseIpv4IntLE(c.netmask);
            dhcp.dns1 = parseIpv4IntLE(c.dns1);
            dhcp.dns2 = parseIpv4IntLE(c.dns2);
            dhcp.serverAddress = dhcp.gateway;
            dhcp.leaseDuration = 86400;
        }
        return dhcp;
    }

    private static List<ScanResult> buildScanResults(VirtualDeviceConfig.WifiConfig c) {
        if (c.scanResults.isEmpty()) return Collections.emptyList();
        List<ScanResult> out = new ArrayList<>(c.scanResults.size());
        long nowMicros = SystemClock.elapsedRealtimeNanos() / 1000L;
        for (VirtualDeviceConfig.ScanEntry entry : c.scanResults) {
            try {
                Constructor<ScanResult> ctor = ScanResult.class.getDeclaredConstructor();
                ctor.setAccessible(true);
                ScanResult sr = ctor.newInstance();
                sr.SSID = entry.ssid;
                sr.BSSID = entry.bssid;
                sr.capabilities = entry.capabilities;
                sr.level = entry.rssi;
                sr.frequency = entry.frequencyMhz;
                sr.timestamp = nowMicros;
                Object wifiSsid = createWifiSsid(entry.ssid);
                if (wifiSsid != null) {
                    try {
                        Field f = ScanResult.class.getDeclaredField("wifiSsid");
                        f.setAccessible(true);
                        f.set(sr, wifiSsid);
                    } catch (Throwable ignored) {
                        // Optional field across framework variants.
                    }
                    try {
                        Method setSsid = ScanResult.class.getMethod("setWifiSsid", wifiSsid.getClass());
                        setSsid.invoke(sr, wifiSsid);
                    } catch (Throwable ignored) {
                        // Optional method across framework variants.
                    }
                }
                out.add(sr);
            } catch (Throwable t) {
                System.err.println("[Artlet][Wifi] Failed to build ScanResult: " + t);
            }
        }
        return out;
    }

    private static Object createWifiSsid(String ssid) {
        if (ssid == null) return null;
        try {
            Class<?> cls = Class.forName("android.net.wifi.WifiSsid");
            Method fromBytes = cls.getMethod("fromBytes", byte[].class);
            return fromBytes.invoke(null, (Object) ssid.getBytes(StandardCharsets.UTF_8));
        } catch (Throwable ignored) {
            return null;
        }
    }

    private static Object wrapParceledListSlice(Class<?> returnType, List<?> list) {
        if (returnType == null || List.class.isAssignableFrom(returnType)) {
            return list;
        }
        try {
            Constructor<?> ctor = returnType.getConstructor(List.class);
            ctor.setAccessible(true);
            return ctor.newInstance(list);
        } catch (Throwable t) {
            throw new IllegalStateException("Failed to construct " + returnType.getName(), t);
        }
    }

    private static void invokeSetter(Object target, String name, Class<?> paramType, Object value) {
        try {
            Method m = target.getClass().getDeclaredMethod(name, paramType);
            m.setAccessible(true);
            m.invoke(target, value);
        } catch (Throwable ignored) {
            // Optional setter across Android framework versions.
        }
    }

    private static InetAddress parseIpv4Address(String ip) {
        byte[] octets = parseIpv4Bytes(ip);
        if (octets == null) return null;
        try {
            return InetAddress.getByAddress(octets);
        } catch (Throwable ignored) {
            return null;
        }
    }

    private static int parseIpv4IntLE(String ip) {
        byte[] b = parseIpv4Bytes(ip);
        if (b == null) return 0;
        return (b[0] & 0xFF)
                | ((b[1] & 0xFF) << 8)
                | ((b[2] & 0xFF) << 16)
                | ((b[3] & 0xFF) << 24);
    }

    private static byte[] parseIpv4Bytes(String ip) {
        if (ip == null || ip.isEmpty()) return null;
        String[] parts = ip.trim().split("\\.");
        if (parts.length != 4) return null;
        byte[] out = new byte[4];
        try {
            for (int i = 0; i < 4; i++) {
                int v = Integer.parseInt(parts[i].trim());
                if (v < 0 || v > 255) return null;
                out[i] = (byte) v;
            }
            return out;
        } catch (NumberFormatException e) {
            return null;
        }
    }

    private static Network createNetwork(int netId) {
        try {
            Constructor<Network> ctor = Network.class.getDeclaredConstructor(int.class);
            ctor.setAccessible(true);
            return ctor.newInstance(netId);
        } catch (Throwable ignored) {
            return null;
        }
    }

    private static Context appContext() {
        HostServiceRegistry.ActivityManagerBridge am = HostServiceRegistry.getActivityManagerBridge();
        return am != null ? am.applicationContext() : null;
    }

    private static void broadcastWifiStateChanged(int prevState, int newState) {
        Context ctx = appContext();
        if (ctx == null) return;
        Intent intent = new Intent(WifiManager.WIFI_STATE_CHANGED_ACTION);
        intent.putExtra(WifiManager.EXTRA_PREVIOUS_WIFI_STATE, prevState);
        intent.putExtra(WifiManager.EXTRA_WIFI_STATE, newState);
        ctx.sendBroadcast(intent);
    }

    private static void broadcastNetworkStateChanged(VirtualDeviceConfig.WifiConfig c, boolean connected) {
        Context ctx = appContext();
        if (ctx == null) return;
        Intent intent = new Intent(WifiManager.NETWORK_STATE_CHANGED_ACTION);
        if (connected) {
            intent.putExtra(WifiManager.EXTRA_BSSID, c.bssid);
            intent.putExtra(WifiManager.EXTRA_WIFI_INFO, buildWifiInfo(c, true));
        }
        ctx.sendBroadcast(intent);
    }

    private static void broadcastScanResultsAvailable() {
        Context ctx = appContext();
        if (ctx == null) return;
        Intent intent = new Intent(WifiManager.SCAN_RESULTS_AVAILABLE_ACTION);
        intent.putExtra(WifiManager.EXTRA_RESULTS_UPDATED, true);
        ctx.sendBroadcast(intent);
    }

    private static void notifyScanCallbacks() {
        for (Object cb : sScanCallbacks) {
            if (cb == null) continue;
            try {
                Method m = cb.getClass().getMethod("onScanResultsAvailable");
                m.setAccessible(true);
                m.invoke(cb);
            } catch (Throwable ignored) {
                // Best-effort callback.
            }
        }
    }
}
