package dev.artlet.services;

import android.os.Handler;
import android.os.Looper;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.FutureTask;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.TimeoutException;

/**
 * Unified virtual-device environment profile loaded from:
 *   1. ARTLET_DEVICE_CONFIG (set by --device-config <path> or environment)
 *   2. <data-dir>/device-env.json
 *   3. Built-in empty defaults (Wi-Fi disabled/disconnected, Location enabled with no fix,
 *      Bluetooth powered OFF with empty bonded devices).
 *
 * Also supports hot-reloading at runtime via `artlet ctl device reload` so live Location,
 * Wi-Fi, and Bluetooth updates propagate to active listeners and broadcast receivers.
 */
public final class VirtualDeviceConfig {
    public static final String DEFAULT_FILENAME = "device-env.json";

    public static final class DeviceIdentity {
        public final String androidId;
        public final String model;
        public final String manufacturer;
        public final String brand;
        public final String device;
        public final String product;
        public final String fingerprint;

        DeviceIdentity(String androidId, String model, String manufacturer,
                       String brand, String device, String product, String fingerprint) {
            this.androidId = androidId;
            this.model = model;
            this.manufacturer = manufacturer;
            this.brand = brand;
            this.device = device;
            this.product = product;
            this.fingerprint = fingerprint;
        }
    }

    public static final class ScanEntry {
        public final String ssid;
        public final String bssid;
        public final int rssi;
        public final int frequencyMhz;
        public final String capabilities;

        ScanEntry(String ssid, String bssid, int rssi, int frequencyMhz, String capabilities) {
            this.ssid = ssid;
            this.bssid = bssid;
            this.rssi = rssi;
            this.frequencyMhz = frequencyMhz;
            this.capabilities = capabilities;
        }
    }

    public static final class WifiConfig {
        public final boolean supported;
        public final boolean enabled;
        public final boolean connected;
        public final String ssid;
        public final String bssid;
        public final String ip;
        public final String gateway;
        public final String netmask;
        public final String dns1;
        public final String dns2;
        public final String macAddress;
        public final int rssi;
        public final int linkSpeedMbps;
        public final int frequencyMhz;
        public final String countryCode;
        public final boolean band5GHz;
        public final boolean band6GHz;
        public final List<ScanEntry> scanResults;

        WifiConfig(boolean supported, boolean enabled, boolean connected,
                   String ssid, String bssid, String ip, String gateway, String netmask,
                   String dns1, String dns2, String macAddress,
                   int rssi, int linkSpeedMbps, int frequencyMhz,
                   String countryCode, boolean band5GHz, boolean band6GHz,
                   List<ScanEntry> scanResults) {
            this.supported = supported;
            this.enabled = enabled;
            this.connected = connected;
            this.ssid = ssid;
            this.bssid = bssid;
            this.ip = ip;
            this.gateway = gateway;
            this.netmask = netmask;
            this.dns1 = dns1;
            this.dns2 = dns2;
            this.macAddress = macAddress;
            this.rssi = rssi;
            this.linkSpeedMbps = linkSpeedMbps;
            this.frequencyMhz = frequencyMhz;
            this.countryCode = countryCode;
            this.band5GHz = band5GHz;
            this.band6GHz = band6GHz;
            this.scanResults = Collections.unmodifiableList(scanResults);
        }

        static WifiConfig emptyDefault() {
            return new WifiConfig(
                    true,   // supported
                    false,  // enabled (default off / disconnected)
                    false,  // connected
                    "",
                    "02:00:00:00:00:00",
                    "",
                    "",
                    "",
                    "",
                    "",
                    "02:00:00:00:00:00",
                    -127,
                    -1,
                    -1,
                    "US",
                    true,
                    false,
                    Collections.emptyList());
        }
    }

    public static final class LocationConfig {
        public final boolean supported;
        public final boolean enabled;
        public final List<String> providers;
        public final boolean hasFix;
        public final String provider;
        public final double latitude;
        public final double longitude;
        public final boolean hasAltitude;
        public final double altitude;
        public final float accuracy;
        public final boolean hasSpeed;
        public final float speed;
        public final boolean hasBearing;
        public final float bearing;

        LocationConfig(boolean supported, boolean enabled, List<String> providers,
                       boolean hasFix, String provider,
                       double latitude, double longitude,
                       boolean hasAltitude, double altitude,
                       float accuracy,
                       boolean hasSpeed, float speed,
                       boolean hasBearing, float bearing) {
            this.supported = supported;
            this.enabled = enabled;
            this.providers = Collections.unmodifiableList(providers);
            this.hasFix = hasFix;
            this.provider = provider;
            this.latitude = latitude;
            this.longitude = longitude;
            this.hasAltitude = hasAltitude;
            this.altitude = altitude;
            this.accuracy = accuracy;
            this.hasSpeed = hasSpeed;
            this.speed = speed;
            this.hasBearing = hasBearing;
            this.bearing = bearing;
        }

        static LocationConfig emptyDefault() {
            return new LocationConfig(
                    true,
                    true,
                    Arrays.asList("gps", "network", "fused", "passive"),
                    false,
                    "gps",
                    0.0,
                    0.0,
                    false,
                    0.0,
                    10.0f,
                    false,
                    0.0f,
                    false,
                    0.0f);
        }
    }

    public static final class BondedDevice {
        public final String name;
        public final String alias;
        public final String address;
        public final int type; // 1=CLASSIC, 2=LE, 3=DUAL
        public final int deviceClass;

        BondedDevice(String name, String alias, String address, int type, int deviceClass) {
            this.name = name;
            this.alias = alias;
            this.address = address;
            this.type = type;
            this.deviceClass = deviceClass;
        }
    }

    public static final class BluetoothConfig {
        public final boolean supported;
        public final boolean bleSupported;
        public final boolean enabled;
        public final String name;
        public final String address;
        public final int scanMode;
        public final List<BondedDevice> bondedDevices;

        BluetoothConfig(boolean supported, boolean bleSupported, boolean enabled,
                        String name, String address, int scanMode,
                        List<BondedDevice> bondedDevices) {
            this.supported = supported;
            this.bleSupported = bleSupported;
            this.enabled = enabled;
            this.name = name;
            this.address = address;
            this.scanMode = scanMode;
            this.bondedDevices = Collections.unmodifiableList(bondedDevices);
        }

        static BluetoothConfig emptyDefault() {
            return new BluetoothConfig(
                    true,
                    true,
                    false, // powered OFF by default
                    "Artlet",
                    "02:00:00:00:00:00",
                    20, // SCAN_MODE_NONE
                    Collections.emptyList());
        }
    }

    public static final class DisplayConfig {
        public static final int DEFAULT_VIRTUAL_STATUS_BAR_DP = 28;
        public static final int DEFAULT_VIRTUAL_NAV_BAR_DP = 24;

        public final int statusBarHeightDp;
        public final int statusBarHeightPx;
        public final int navigationBarHeightDp;
        public final int navigationBarHeightPx;
        public final int cutoutTopDp;
        public final int cutoutLeftDp;
        public final int cutoutRightDp;
        public final int cutoutBottomDp;
        public final boolean virtualStatusBar;
        public final boolean virtualNavBar;
        public final String clock;
        public final int batteryPercent;

        DisplayConfig(int statusBarHeightDp, int statusBarHeightPx,
                      int navigationBarHeightDp, int navigationBarHeightPx,
                      int cutoutTopDp, int cutoutLeftDp, int cutoutRightDp, int cutoutBottomDp,
                      boolean virtualStatusBar, boolean virtualNavBar,
                      String clock, int batteryPercent) {
            this.statusBarHeightDp = Math.max(0, statusBarHeightDp);
            this.statusBarHeightPx = statusBarHeightPx >= 0 ? statusBarHeightPx : -1;
            this.navigationBarHeightDp = Math.max(0, navigationBarHeightDp);
            this.navigationBarHeightPx = navigationBarHeightPx >= 0 ? navigationBarHeightPx : -1;
            this.cutoutTopDp = Math.max(0, cutoutTopDp);
            this.cutoutLeftDp = Math.max(0, cutoutLeftDp);
            this.cutoutRightDp = Math.max(0, cutoutRightDp);
            this.cutoutBottomDp = Math.max(0, cutoutBottomDp);
            this.virtualStatusBar = virtualStatusBar;
            this.virtualNavBar = virtualNavBar;
            this.clock = clock != null ? clock : "";
            this.batteryPercent = Math.max(0, Math.min(100, batteryPercent));
        }

        public static int dpToPx(int dp, int densityDpi) {
            if (dp <= 0) return 0;
            int dpi = densityDpi > 0 ? densityDpi : DeviceState.DEFAULT_DENSITY_DPI;
            return Math.round(dp * (dpi / 160.0f));
        }

        public int statusBarPx(int densityDpi) {
            if (statusBarHeightPx >= 0) return statusBarHeightPx;
            return dpToPx(statusBarHeightDp, densityDpi);
        }

        public int navigationBarPx(int densityDpi) {
            if (navigationBarHeightPx >= 0) return navigationBarHeightPx;
            return dpToPx(navigationBarHeightDp, densityDpi);
        }

        public int cutoutTopPx(int densityDpi) {
            return dpToPx(cutoutTopDp, densityDpi);
        }

        public int cutoutLeftPx(int densityDpi) {
            return dpToPx(cutoutLeftDp, densityDpi);
        }

        public int cutoutRightPx(int densityDpi) {
            return dpToPx(cutoutRightDp, densityDpi);
        }

        public int cutoutBottomPx(int densityDpi) {
            return dpToPx(cutoutBottomDp, densityDpi);
        }

        public boolean hasAnyInsets(int densityDpi) {
            return statusBarPx(densityDpi) > 0
                    || navigationBarPx(densityDpi) > 0
                    || cutoutTopPx(densityDpi) > 0
                    || cutoutLeftPx(densityDpi) > 0
                    || cutoutRightPx(densityDpi) > 0
                    || cutoutBottomPx(densityDpi) > 0;
        }

        static DisplayConfig emptyDefault() {
            return parseDisplay(null);
        }
    }

    /** State shared by the framework managers, sticky broadcasts and status bar. */
    public static final class PowerConfig {
        public final int level, plugged, capacityMah, voltageMv, temperatureDeciC;
        public final boolean interactive, powerSave;

        private PowerConfig(JSONObject power, int level) {
            this.level = level;
            int source = power == null ? 0 : power.optInt("plugged", 0);
            plugged = (source == 1 || source == 2 || source == 4 || source == 8) ? source : 0;
            capacityMah = bounded(power, "capacityMah", 4500, 1, 100000);
            voltageMv = bounded(power, "voltageMv", 3850, 0, 20000);
            temperatureDeciC = bounded(power, "temperatureDeciC", 250, -500, 1000);
            interactive = power == null || power.optBoolean("interactive", true);
            powerSave = power != null && power.optBoolean("powerSave", false);
        }

        private static int bounded(JSONObject obj, String key, int fallback, int min, int max) {
            return obj == null ? fallback : Math.max(min, Math.min(max, obj.optInt(key, fallback)));
        }

        int status() {
            if (plugged == 0) return android.os.BatteryManager.BATTERY_STATUS_DISCHARGING;
            return level == 100 ? android.os.BatteryManager.BATTERY_STATUS_FULL
                    : android.os.BatteryManager.BATTERY_STATUS_CHARGING;
        }

        int chargeUah() { return capacityMah * level * 10; }
    }

    public static final class CameraEntry {
        public final String id;          // "0" (back) or "1" (front)
        public final int numericId;      // 0 or 1
        public final boolean front;
        public final boolean enabled;
        public final boolean hasImage;
        public final int width;
        public final int height;
        public final int orientation;
        public final int fps;

        CameraEntry(int numericId, boolean front, boolean enabled, boolean hasImage,
                    int width, int height, int orientation, int fps) {
            this.numericId = numericId;
            this.id = Integer.toString(numericId);
            this.front = front;
            this.enabled = enabled;
            this.hasImage = hasImage;
            this.width = width;
            this.height = height;
            this.orientation = orientation;
            this.fps = fps;
        }

        static CameraEntry disabled(int numericId, boolean front) {
            return new CameraEntry(numericId, front, false, false, 1280, 960,
                    front ? 270 : 90, 30);
        }

        static CameraEntry defaultSlot(int numericId, boolean front, boolean defaultEnabled) {
            return new CameraEntry(numericId, front, defaultEnabled, false, 1280,
                    defaultEnabled ? 720 : 960, front ? 270 : 90, 30);
        }

        public boolean geometryEquals(CameraEntry other) {
            return other != null
                    && this.enabled == other.enabled
                    && this.width == other.width
                    && this.height == other.height
                    && this.orientation == other.orientation
                    && this.fps == other.fps;
        }
    }

    public static final class CamerasConfig {
        public final CameraEntry back;
        public final CameraEntry front;
        public final long generation;

        CamerasConfig(CameraEntry back, CameraEntry front, long generation) {
            this.back = back;
            this.front = front;
            this.generation = generation;
        }

        static CamerasConfig emptyDefault() {
            return new CamerasConfig(
                    CameraEntry.disabled(0, false),
                    CameraEntry.disabled(1, true),
                    0L);
        }

        static CamerasConfig defaultForMask(int defaultMask) {
            return new CamerasConfig(
                    CameraEntry.defaultSlot(0, false, (defaultMask & 1) != 0),
                    CameraEntry.defaultSlot(1, true, (defaultMask & 2) != 0),
                    0L);
        }

        public boolean hasBack() { return back != null && back.enabled; }
        public boolean hasFront() { return front != null && front.enabled; }
        public boolean hasAny() { return hasBack() || hasFront(); }

        public List<CameraEntry> enabledCameras() {
            List<CameraEntry> out = new ArrayList<>(2);
            if (hasBack()) out.add(back);
            if (hasFront()) out.add(front);
            return Collections.unmodifiableList(out);
        }

        public CameraEntry getById(String cameraId) {
            if ("0".equals(cameraId)) return hasBack() ? back : null;
            if ("1".equals(cameraId)) return hasFront() ? front : null;
            return null;
        }
    }

    public static final class Snapshot {
        public final String sourcePath;
        public final DeviceIdentity device;
        public final DisplayConfig display;
        public final WifiConfig wifi;
        public final LocationConfig location;
        public final BluetoothConfig bluetooth;
        public final PowerConfig power;
        public final CamerasConfig cameras;
        public final boolean keyguardLocked, keyguardSecure, usbHostSupported;

        Snapshot(String sourcePath, DeviceIdentity device, DisplayConfig display,
                 WifiConfig wifi, LocationConfig location, BluetoothConfig bluetooth,
                 CamerasConfig cameras, JSONObject root) {
            this.sourcePath = sourcePath;
            this.device = device;
            this.display = display;
            this.wifi = wifi;
            this.location = location;
            this.bluetooth = bluetooth;
            this.cameras = cameras != null ? cameras : CamerasConfig.emptyDefault();
            this.power = new PowerConfig(root.optJSONObject("power"), display.batteryPercent);
            JSONObject keyguard = root.optJSONObject("keyguard");
            keyguardLocked = keyguard != null && keyguard.optBoolean("locked", false);
            keyguardSecure = keyguard != null && keyguard.optBoolean("secure", false);
            JSONObject usb = root.optJSONObject("usb");
            usbHostSupported = usb == null || usb.optBoolean("hostSupported", true);
        }

        static Snapshot defaults() {
            return defaultsWithCameras(CamerasConfig.emptyDefault());
        }

        static Snapshot defaultsWithCameras(CamerasConfig cameras) {
            return new Snapshot(
                    "",
                    new DeviceIdentity("", "", "", "", "", "", ""),
                    DisplayConfig.emptyDefault(),
                    WifiConfig.emptyDefault(),
                    LocationConfig.emptyDefault(),
                    BluetoothConfig.emptyDefault(),
                    cameras != null ? cameras : CamerasConfig.emptyDefault(),
                    new JSONObject());
        }
    }

    public interface ReloadListener {
        void onConfigReloaded(Snapshot previous, Snapshot current);
    }

    private static volatile File sDataDir;
    private static volatile Snapshot sCurrent = Snapshot.defaults();
    private static final java.util.concurrent.atomic.AtomicLong sCameraGeneration =
            new java.util.concurrent.atomic.AtomicLong(1L);
    private static final CopyOnWriteArrayList<ReloadListener> sListeners = new CopyOnWriteArrayList<>();

    private VirtualDeviceConfig() {}

    public static void install(DeviceState state) {
        sDataDir = state != null ? state.containerDir : null;
        sListeners.clear();
        Snapshot loaded = loadFromDisk(sDataDir, false);
        sCurrent = loaded;
        applyIdentitySettings(loaded);
    }

    public static void clear() {
        sListeners.clear();
        sCurrent = Snapshot.defaults();
        sDataDir = null;
    }

    public static Snapshot get() {
        return sCurrent;
    }

    public static void addReloadListener(ReloadListener listener) {
        if (listener != null) {
            sListeners.addIfAbsent(listener);
        }
    }

    public static void removeReloadListener(ReloadListener listener) {
        if (listener != null) {
            sListeners.remove(listener);
        }
    }

    public static String reload() {
        // 1. Parse and validate the Java snapshot first before staging native state.
        Snapshot next = loadFromDisk(sDataDir, true);
        // 2. Stage native camera config + decode changed static images into a new
        //    generation without mutating live camera slots until main-loop commit.
        long stagedCamGen = HostCameraService.stageAndDecodeReload(next.cameras, true);
        // The control thread may race an onReceive that reads both the sticky intent
        // and the manager. Publish between main-loop callbacks, then commit native
        // camera state, invalidate caches, and schedule notifications atomically.
        Looper main = Looper.getMainLooper();
        if (main == null || Looper.myLooper() == main) {
            return applyReload(next, stagedCamGen);
        }
        FutureTask<String> task = new FutureTask<>(() -> applyReload(next, stagedCamGen));
        if (!new Handler(main).post(task)) {
            HostCameraService.abortStagedReload(stagedCamGen);
            throw new IllegalStateException("Main looper stopped");
        }
        try {
            return task.get(5, TimeUnit.SECONDS);
        } catch (InterruptedException interrupted) {
            task.cancel(false);
            HostCameraService.abortStagedReload(stagedCamGen);
            Thread.currentThread().interrupt();
            throw new IllegalStateException("Device reload interrupted", interrupted);
        } catch (TimeoutException | ExecutionException error) {
            task.cancel(false);
            HostCameraService.abortStagedReload(stagedCamGen);
            throw new IllegalStateException("Device reload failed", error);
        }
    }

    private static String applyReload(Snapshot next, long stagedCamGen) {
        // Commit native camera state right before publishing sCurrent so live Java
        // and native camera views switch together and stay consistent on failure.
        HostCameraService.commitStagedReload(stagedCamGen);
        Snapshot prev = sCurrent;
        sCurrent = next;
        applyIdentitySettings(next);
        for (ReloadListener listener : sListeners) {
            try {
                listener.onConfigReloaded(prev, next);
            } catch (Throwable t) {
                System.err.println("[Artlet][DeviceConfig] Reload listener warning: " + t);
            }
        }
        return "source=" + (next.sourcePath.isEmpty() ? "default" : next.sourcePath)
                + ";statusBarDp=" + next.display.statusBarHeightDp
                + ";navBarDp=" + next.display.navigationBarHeightDp
                + ";virtualBar=" + (next.display.virtualStatusBar ? "on" : "off")
                + ";wifi=" + (next.wifi.enabled ? (next.wifi.connected ? "connected" : "enabled") : "off")
                + ";location=" + (next.location.hasFix ? "fix" : "empty")
                + ";bluetooth=" + (next.bluetooth.enabled ? "on" : "off")
                + ";cameras=" + (next.cameras.hasBack() ? "back" : "")
                + (next.cameras.hasBack() && next.cameras.hasFront() ? "+" : "")
                + (next.cameras.hasFront() ? "front" : (!next.cameras.hasBack() ? "none" : ""));
    }

    private static void applyIdentitySettings(Snapshot snap) {
        if (snap == null) return;
        if (snap.device != null
                && snap.device.androidId != null && !snap.device.androidId.isEmpty()) {
            HostContentResolver.putSetting("secure", "android_id", snap.device.androidId);
        }
        if (snap.location != null) {
            boolean locOn = snap.location.supported && snap.location.enabled;
            HostContentResolver.putSetting("secure", "location_mode", locOn ? "3" : "0");
            HostContentResolver.putSetting("secure", "location_providers_allowed",
                    locOn ? String.join(",", snap.location.providers) : "");
        }
    }

    public static File resolveConfigFile(File dataDir) {
        String envPath = System.getenv("ARTLET_DEVICE_CONFIG");
        if (envPath != null && !envPath.trim().isEmpty()) {
            return new File(envPath.trim());
        }
        if (dataDir != null) {
            File local = new File(dataDir, DEFAULT_FILENAME);
            if (local.isFile()) {
                return local;
            }
        }
        return null;
    }

    private static Snapshot loadFromDisk(File dataDir, boolean strictCamera) {
        final int defaultCamMask = parseDefaultCameraMask();
        File file = resolveConfigFile(dataDir);
        if (file == null || !file.isFile()) {
            return Snapshot.defaultsWithCameras(CamerasConfig.defaultForMask(defaultCamMask));
        }
        try {
            String raw = readUtf8(file);
            JSONObject root = new JSONObject(raw);
            DeviceIdentity dev = parseDevice(root.optJSONObject("device"));
            JSONObject display = root.optJSONObject("display");
            JSONObject power = root.optJSONObject("power");
            if (power != null && power.has("level")) {
                if (display == null) display = new JSONObject();
                display.put("batteryPercent", power.getInt("level"));
            }
            DisplayConfig disp = parseDisplay(display);
            WifiConfig wifi = parseWifi(root.optJSONObject("wifi"));
            LocationConfig loc = parseLocation(root.optJSONObject("location"));
            BluetoothConfig bt = parseBluetooth(root.optJSONObject("bluetooth"));
            CamerasConfig cams = parseCameras(root.optJSONObject("cameras"), defaultCamMask, strictCamera);
            return new Snapshot(file.getAbsolutePath(), dev, disp, wifi, loc, bt, cams, root);
        } catch (Throwable t) {
            if (strictCamera) {
                throw new IllegalStateException("Failed to parse " + file + ": " + t.getMessage(), t);
            }
            System.err.println("[Artlet][DeviceConfig] Failed to parse " + file + ": " + t);
            return Snapshot.defaultsWithCameras(CamerasConfig.defaultForMask(defaultCamMask));
        }
    }

    private static int parseDefaultCameraMask() {
        String raw = System.getenv("ARTLET_CAMERA_DEFAULT_SLOTS");
        if (raw == null) return 0;
        String s = raw.trim().toLowerCase(java.util.Locale.ROOT);
        if ("back".equals(s)) return 1;
        if ("front".equals(s)) return 2;
        if ("both".equals(s)) return 3;
        return 0;
    }

    private static CamerasConfig parseCameras(JSONObject obj, int defaultMask, boolean strict) {
        if (obj == null) {
            return CamerasConfig.defaultForMask(defaultMask);
        }
        CameraEntry back = parseCameraEntry(obj.optJSONObject("back"), 0, false, (defaultMask & 1) != 0, strict);
        CameraEntry front = parseCameraEntry(obj.optJSONObject("front"), 1, true, (defaultMask & 2) != 0, strict);
        return new CamerasConfig(back, front, sCameraGeneration.incrementAndGet());
    }

    private static CameraEntry parseCameraEntry(JSONObject obj, int numericId, boolean front,
                                                boolean defaultEnabled, boolean strict) {
        if (obj == null) {
            return CameraEntry.defaultSlot(numericId, front, defaultEnabled);
        }
        boolean enabled = obj.has("enabled") ? obj.optBoolean("enabled", false) : defaultEnabled;
        int defaultOri = front ? 270 : 90;
        int defaultH = defaultEnabled ? 720 : 960;
        int width = obj.optInt("width", 1280);
        int height = obj.optInt("height", defaultH);
        int orientation = obj.optInt("orientation", defaultOri);
        int fps = obj.optInt("fps", 30);

        if (width < 640 || width > 3840 || (width & 1) != 0) {
            if (strict) throw new IllegalArgumentException("camera width out of range: " + width);
            width = 1280;
        }
        if (height < 480 || height > 2160 || (height & 1) != 0) {
            if (strict) throw new IllegalArgumentException("camera height out of range: " + height);
            height = defaultH;
        }
        if (orientation != 0 && orientation != 90 && orientation != 180 && orientation != 270) {
            if (strict) throw new IllegalArgumentException("camera orientation invalid: " + orientation);
            orientation = defaultOri;
        }
        if (fps != 15 && fps != 24 && fps != 30) {
            if (strict) throw new IllegalArgumentException("camera fps invalid: " + fps);
            fps = 30;
        }
        // Do not retain raw host image paths in guest-visible Java snapshots;
        // host C++ CameraSourceRegistry owns path resolution and O_NOFOLLOW loading.
        String imageRaw = obj.optString("image", "").trim();
        boolean hasImage = enabled && !imageRaw.isEmpty();
        return new CameraEntry(numericId, front, enabled, hasImage, width, height, orientation, fps);
    }

    private static DeviceIdentity parseDevice(JSONObject obj) {
        if (obj == null) {
            return new DeviceIdentity("", "", "", "", "", "", "");
        }
        return new DeviceIdentity(
                obj.optString("androidId", ""),
                obj.optString("model", ""),
                obj.optString("manufacturer", ""),
                obj.optString("brand", ""),
                obj.optString("device", ""),
                obj.optString("product", ""),
                obj.optString("fingerprint", ""));
    }

    private static int parseEnvInt(String key, int fallback) {
        String raw = System.getenv(key);
        if (raw == null || raw.trim().isEmpty()) return fallback;
        try {
            return Integer.parseInt(raw.trim());
        } catch (NumberFormatException ignored) {
            return fallback;
        }
    }

    private static boolean parseEnvBool(String key) {
        String raw = System.getenv(key);
        if (raw == null) return false;
        String s = raw.trim().toLowerCase(java.util.Locale.ROOT);
        return "1".equals(s) || "true".equals(s) || "yes".equals(s) || "on".equals(s);
    }

    private static DisplayConfig parseDisplay(JSONObject obj) {
        boolean envVirtualStatus = parseEnvBool("ARTLET_VIRTUAL_STATUS_BAR");
        boolean envVirtualNav = parseEnvBool("ARTLET_VIRTUAL_NAV_BAR");
        int envStatusDp = parseEnvInt("ARTLET_STATUS_BAR_DP", -1);
        int envNavDp = parseEnvInt("ARTLET_NAV_BAR_DP", -1);

        boolean virtualStatus = obj != null && obj.has("virtualStatusBar")
                ? obj.optBoolean("virtualStatusBar", false)
                : envVirtualStatus;
        boolean virtualNav = obj != null && obj.has("virtualNavBar")
                ? obj.optBoolean("virtualNavBar", false)
                : envVirtualNav;

        int statusPx = obj != null && obj.has("statusBarHeightPx") && !obj.isNull("statusBarHeightPx")
                ? Math.max(0, obj.optInt("statusBarHeightPx", 0)) : -1;
        int navPx = obj != null && obj.has("navigationBarHeightPx") && !obj.isNull("navigationBarHeightPx")
                ? Math.max(0, obj.optInt("navigationBarHeightPx", 0)) : -1;

        int statusDp;
        if (obj != null && obj.has("statusBarHeightDp") && !obj.isNull("statusBarHeightDp")) {
            statusDp = Math.max(0, obj.optInt("statusBarHeightDp", 0));
        } else if (statusPx >= 0) {
            statusDp = 0;
        } else if (envStatusDp >= 0) {
            statusDp = envStatusDp;
        } else {
            statusDp = virtualStatus ? DisplayConfig.DEFAULT_VIRTUAL_STATUS_BAR_DP : 0;
        }

        int navDp;
        if (obj != null && obj.has("navigationBarHeightDp") && !obj.isNull("navigationBarHeightDp")) {
            navDp = Math.max(0, obj.optInt("navigationBarHeightDp", 0));
        } else if (navPx >= 0) {
            navDp = 0;
        } else if (envNavDp >= 0) {
            navDp = envNavDp;
        } else {
            navDp = virtualNav ? DisplayConfig.DEFAULT_VIRTUAL_NAV_BAR_DP : 0;
        }

        int cutTop = 0, cutLeft = 0, cutRight = 0, cutBottom = 0;
        if (obj != null) {
            JSONObject cut = obj.optJSONObject("cutout");
            if (cut != null) {
                cutTop = Math.max(0, cut.optInt("topDp", 0));
                cutLeft = Math.max(0, cut.optInt("leftDp", 0));
                cutRight = Math.max(0, cut.optInt("rightDp", 0));
                cutBottom = Math.max(0, cut.optInt("bottomDp", 0));
            } else if (obj.has("cutoutTopDp")) {
                cutTop = Math.max(0, obj.optInt("cutoutTopDp", 0));
            }
        }
        String clock = obj != null ? obj.optString("clock", "") : "";
        int battery = obj != null ? obj.optInt("batteryPercent", 100) : 100;
        return new DisplayConfig(statusDp, statusPx, navDp, navPx,
                cutTop, cutLeft, cutRight, cutBottom,
                virtualStatus, virtualNav, clock, battery);
    }

    private static WifiConfig parseWifi(JSONObject obj) {
        if (obj == null) {
            return WifiConfig.emptyDefault();
        }
        boolean supported = obj.optBoolean("supported", true);
        boolean connected = supported && obj.optBoolean("connected", false);
        boolean enabled = supported && obj.optBoolean("enabled", connected);
        if (!enabled) connected = false;
        String ssid = obj.optString("ssid", connected ? "ArtletWiFi" : "");
        String bssid = obj.optString("bssid", connected ? "02:11:22:33:44:55" : "02:00:00:00:00:00");
        String ip = obj.optString("ip", connected ? "192.168.1.42" : "");
        String gateway = obj.optString("gateway", connected ? "192.168.1.1" : "");
        String netmask = obj.optString("netmask", connected ? "255.255.255.0" : "");
        String dns1 = obj.optString("dns1", connected ? "8.8.8.8" : "");
        String dns2 = obj.optString("dns2", connected ? "8.8.4.4" : "");
        String mac = obj.optString("macAddress", "02:00:00:00:00:00");
        int rssi = obj.optInt("rssi", connected ? -55 : -127);
        int linkSpeed = obj.optInt("linkSpeedMbps", connected ? 433 : -1);
        int freq = obj.optInt("frequencyMhz", connected ? 5180 : -1);
        String country = obj.optString("countryCode", "US");
        boolean band5 = obj.optBoolean("band5GHz", true);
        boolean band6 = obj.optBoolean("band6GHz", false);

        List<ScanEntry> scans = new ArrayList<>();
        JSONArray arr = obj.optJSONArray("scanResults");
        if (arr != null) {
            for (int i = 0; i < arr.length(); i++) {
                JSONObject item = arr.optJSONObject(i);
                if (item == null) continue;
                scans.add(new ScanEntry(
                        item.optString("ssid", ""),
                        item.optString("bssid", "02:00:00:00:00:01"),
                        item.optInt("rssi", -60),
                        item.optInt("frequencyMhz", 2437),
                        item.optString("capabilities", "[WPA2-PSK-CCMP][ESS]")));
            }
        }
        return new WifiConfig(supported, enabled, connected, ssid, bssid, ip, gateway, netmask,
                dns1, dns2, mac, rssi, linkSpeed, freq, country, band5, band6, scans);
    }

    private static LocationConfig parseLocation(JSONObject obj) {
        if (obj == null) {
            return LocationConfig.emptyDefault();
        }
        boolean supported = obj.optBoolean("supported", true);
        boolean enabled = supported && obj.optBoolean("enabled", true);
        List<String> providers = new ArrayList<>();
        JSONArray pArr = obj.optJSONArray("providers");
        if (pArr != null && pArr.length() > 0) {
            for (int i = 0; i < pArr.length(); i++) {
                String p = pArr.optString(i, "").trim();
                if (!p.isEmpty()) providers.add(p);
            }
        }
        if (providers.isEmpty()) {
            providers = Arrays.asList("gps", "network", "fused", "passive");
        }
        boolean hasFix = enabled && obj.has("latitude") && obj.has("longitude")
                && !obj.isNull("latitude") && !obj.isNull("longitude");
        double lat = hasFix ? obj.optDouble("latitude", 0.0) : 0.0;
        double lon = hasFix ? obj.optDouble("longitude", 0.0) : 0.0;
        boolean hasAlt = obj.has("altitude") && !obj.isNull("altitude");
        double alt = hasAlt ? obj.optDouble("altitude", 0.0) : 0.0;
        float acc = (float) obj.optDouble("accuracy", 10.0);
        boolean hasSpeed = obj.has("speed") && !obj.isNull("speed");
        float speed = hasSpeed ? (float) obj.optDouble("speed", 0.0) : 0.0f;
        boolean hasBearing = obj.has("bearing") && !obj.isNull("bearing");
        float bearing = hasBearing ? (float) obj.optDouble("bearing", 0.0) : 0.0f;
        String provider = obj.optString("provider", "gps");
        return new LocationConfig(supported, enabled, providers, hasFix, provider,
                lat, lon, hasAlt, alt, acc, hasSpeed, speed, hasBearing, bearing);
    }

    private static BluetoothConfig parseBluetooth(JSONObject obj) {
        if (obj == null) {
            return BluetoothConfig.emptyDefault();
        }
        boolean supported = obj.optBoolean("supported", true);
        boolean bleSupported = supported && obj.optBoolean("bleSupported", true);
        boolean enabled = supported && obj.optBoolean("enabled", false);
        String name = obj.optString("name", "Artlet");
        String address = obj.optString("address", "02:00:00:00:00:00").toUpperCase(java.util.Locale.ROOT);
        int scanMode = obj.optInt("scanMode", enabled ? 21 : 20); // CONNECTABLE=21, NONE=20

        List<BondedDevice> bonded = new ArrayList<>();
        JSONArray arr = obj.optJSONArray("bondedDevices");
        if (arr != null) {
            for (int i = 0; i < arr.length(); i++) {
                JSONObject item = arr.optJSONObject(i);
                if (item == null) continue;
                String dAddr = item.optString("address", "").trim().toUpperCase(java.util.Locale.ROOT);
                if (dAddr.isEmpty()) continue;
                String dName = item.optString("name", "Bluetooth Device");
                String dAlias = item.optString("alias", dName);
                int type = parseBtDeviceType(item.opt("type"));
                int devClass = item.optInt("deviceClass", 0x240404); // Audio/Video Wearable Headset
                bonded.add(new BondedDevice(dName, dAlias, dAddr, type, devClass));
            }
        }
        return new BluetoothConfig(supported, bleSupported, enabled, name, address, scanMode, bonded);
    }

    private static int parseBtDeviceType(Object raw) {
        if (raw instanceof Number) return ((Number) raw).intValue();
        if (raw instanceof String) {
            String s = ((String) raw).trim().toLowerCase(java.util.Locale.ROOT);
            if ("classic".equals(s)) return 1;
            if ("le".equals(s) || "ble".equals(s)) return 2;
            if ("dual".equals(s)) return 3;
        }
        return 1; // DEVICE_TYPE_CLASSIC
    }

    private static String readUtf8(File file) throws Exception {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        try (FileInputStream in = new FileInputStream(file)) {
            byte[] buf = new byte[4096];
            int n;
            while ((n = in.read(buf)) >= 0) out.write(buf, 0, n);
        }
        return out.toString(StandardCharsets.UTF_8.name());
    }
}
