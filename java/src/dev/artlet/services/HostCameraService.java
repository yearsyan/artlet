package dev.artlet.services;

import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.hardware.camera2.params.SessionConfiguration;

import dev.artlet.services.camera.CameraCharacteristicsFactory;
import dev.artlet.services.camera.CameraFrameworkAccess;
import dev.artlet.services.camera.CameraRequestTemplates;
import dev.artlet.services.camera.HostCameraDevice;
import dev.artlet.window.HostContext;

import java.lang.reflect.Method;
import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * In-process android.hardware.ICameraService ("media.camera") implementation
 * supporting LIMITED-level Camera2 and CameraX flows backed by VirtualDeviceConfig
 * static image frame sources (front and back cameras).
 */
public final class HostCameraService {
    private static final String SERVICE_NAME = "media.camera";
    private static final String INTERFACE_NAME = "android.hardware.ICameraService";
    private static final int MAX_DECODED_DIM = 4096;
    private static final long MAX_DECODED_BYTES = 64L * 1024L * 1024L;

    private static volatile DeviceState sState;
    private static final CopyOnWriteArrayList<Object> sListeners = new CopyOnWriteArrayList<>();
    private static final Object sDevicesLock = new Object();
    private static final Map<String, HostCameraDevice> sOpenDevices = new HashMap<>();
    private static volatile ExecutorService sListenerDispatcher;

    private HostCameraService() {}

    // Private host-confined camera source staging & authorization hooks registered by art_jni.cpp.
    private static native long nativeStageCameraReload(String[] outError);
    private static native byte[] nativeReadStagedCameraImageBytes(long gen, int cameraId);
    private static native boolean nativeSetStagedCameraDecodedFrame(
            long gen, int cameraId, byte[] rgba, int width, int height);
    private static native boolean nativeCommitStagedCameraReload(long gen, String[] outError);
    private static native void nativeAbortStagedCameraReload(long gen);
    private static native void nativeSetCameraSessionOpen(int cameraId, boolean open);

    public static void install(DeviceState state) throws Exception {
        sState = state;
        sListeners.clear();
        synchronized (sDevicesLock) {
            sOpenDevices.clear();
            ExecutorService prev = sListenerDispatcher;
            if (prev != null) prev.shutdownNow();
            sListenerDispatcher = Executors.newSingleThreadExecutor(r -> {
                Thread t = new Thread(r, "ArtletCamSvcCb");
                t.setDaemon(true);
                return t;
            });
        }
        long initialGen = stageAndDecodeReload(VirtualDeviceConfig.get().cameras, false);
        if (initialGen > 0L) {
            try {
                commitStagedReload(initialGen);
            } catch (Throwable t) {
                abortStagedReload(initialGen);
                System.err.println("[Artlet][Camera] Initial camera image commit failed: " + t);
            }
        }
        VirtualDeviceConfig.addReloadListener(HostCameraService::onConfigReloaded);
        HostServiceRegistry.registerLocalAidlService(
                SERVICE_NAME, INTERFACE_NAME, HostCameraService::invoke);
    }

    public static void clear() {
        List<HostCameraDevice> toClose;
        ExecutorService dispatcher;
        synchronized (sDevicesLock) {
            toClose = new ArrayList<>(sOpenDevices.values());
            sOpenDevices.clear();
            dispatcher = sListenerDispatcher;
            sListenerDispatcher = null;
        }
        for (HostCameraDevice dev : toClose) {
            try {
                setSessionOpenBestEffort(dev.config().numericId, false);
                dev.forceDisconnect();
            } catch (Throwable ignored) {}
        }
        setSessionOpenBestEffort(0, false);
        setSessionOpenBestEffort(1, false);
        if (dispatcher != null) {
            dispatcher.shutdownNow();
        }
        sListeners.clear();
        sState = null;
    }

    /**
     * Stages host camera configuration and decodes any changed static images into
     * a pending native generation without mutating live streaming sources yet.
     * Returns the staged generation ID (> 0), or 0 when native hooks are unavailable
     * or non-strict startup decoding fell back to synthetic frames.
     */
    static long stageAndDecodeReload(VirtualDeviceConfig.CamerasConfig cams, boolean strict) {
        String[] errOut = new String[1];
        long gen;
        try {
            gen = nativeStageCameraReload(errOut);
        } catch (UnsatisfiedLinkError ignored) {
            // Standalone Java test without native camera registry.
            return 0L;
        }
        if (gen <= 0L) {
            String msg = (errOut[0] != null && !errOut[0].isEmpty())
                    ? errOut[0] : "invalid camera configuration";
            if (strict) {
                throw new IllegalStateException("Camera config reload failed: " + msg);
            }
            System.err.println("[Artlet][Camera] " + msg);
            return 0L;
        }
        try {
            if (cams != null) {
                decodeStagedSlot(gen, cams.back);
                decodeStagedSlot(gen, cams.front);
            }
            return gen;
        } catch (Throwable t) {
            abortStagedReload(gen);
            if (strict) {
                if (t instanceof RuntimeException) throw (RuntimeException) t;
                throw new IllegalStateException("Camera image decode failed: " + t.getMessage(), t);
            }
            System.err.println("[Artlet][Camera] " + t.getMessage());
            return 0L;
        }
    }

    static void commitStagedReload(long gen) {
        if (gen <= 0L) return;
        String[] errOut = new String[1];
        boolean ok;
        try {
            ok = nativeCommitStagedCameraReload(gen, errOut);
        } catch (UnsatisfiedLinkError ignored) {
            return;
        }
        if (!ok) {
            abortStagedReload(gen);
            String msg = (errOut[0] != null && !errOut[0].isEmpty())
                    ? errOut[0] : "camera commit failed";
            throw new IllegalStateException("Camera config commit failed: " + msg);
        }
    }

    static void abortStagedReload(long gen) {
        if (gen <= 0L) return;
        try {
            nativeAbortStagedCameraReload(gen);
        } catch (Throwable ignored) {}
    }

    private static void decodeStagedSlot(long gen, VirtualDeviceConfig.CameraEntry entry) {
        if (entry == null || !entry.enabled || !entry.hasImage) return;
        byte[] encoded = nativeReadStagedCameraImageBytes(gen, entry.numericId);
        // Empty means native staging reused the already-decoded live source for this fingerprint.
        if (encoded == null || encoded.length == 0) return;

        // First pass: inspect image dimensions without allocating pixel memory.
        BitmapFactory.Options boundsOpts = new BitmapFactory.Options();
        boundsOpts.inJustDecodeBounds = true;
        BitmapFactory.decodeByteArray(encoded, 0, encoded.length, boundsOpts);
        int outW = boundsOpts.outWidth;
        int outH = boundsOpts.outHeight;
        if (outW <= 0 || outH <= 0) {
            throw new IllegalStateException("Failed to decode static image for camera " + entry.id);
        }
        if (outW > MAX_DECODED_DIM || outH > MAX_DECODED_DIM) {
            throw new IllegalStateException(
                    "Static image for camera " + entry.id + " exceeds maximum dimension " + MAX_DECODED_DIM);
        }
        long byteCount = (long) outW * (long) outH * 4L;
        if (byteCount <= 0L || byteCount > MAX_DECODED_BYTES) {
            throw new IllegalStateException(
                    "Static image for camera " + entry.id + " exceeds 64 MiB decoded pixel limit");
        }

        // Second pass: decode full RGBA pixels within verified limits.
        BitmapFactory.Options decodeOpts = new BitmapFactory.Options();
        decodeOpts.inPreferredConfig = Bitmap.Config.ARGB_8888;
        Bitmap decoded = BitmapFactory.decodeByteArray(encoded, 0, encoded.length, decodeOpts);
        if (decoded == null) {
            throw new IllegalStateException("Failed to decode static image for camera " + entry.id);
        }
        try {
            Bitmap rgbaBmp = decoded.getConfig() == Bitmap.Config.ARGB_8888
                    ? decoded : decoded.copy(Bitmap.Config.ARGB_8888, false);
            if (rgbaBmp == null) {
                throw new IllegalStateException(
                        "Failed to convert camera " + entry.id + " bitmap to ARGB_8888");
            }
            try {
                int w = rgbaBmp.getWidth();
                int h = rgbaBmp.getHeight();
                long actualBytes = (long) w * (long) h * 4L;
                if (w <= 0 || h <= 0 || w > MAX_DECODED_DIM || h > MAX_DECODED_DIM
                        || actualBytes <= 0L || actualBytes > MAX_DECODED_BYTES) {
                    throw new IllegalStateException(
                            "Decoded bitmap for camera " + entry.id + " exceeds pixel limits");
                }
                ByteBuffer buf = ByteBuffer.allocate((int) actualBytes);
                rgbaBmp.copyPixelsToBuffer(buf);
                boolean installed = nativeSetStagedCameraDecodedFrame(
                        gen, entry.numericId, buf.array(), w, h);
                if (!installed) {
                    throw new IllegalStateException(
                            "Native camera registry rejected decoded frame for camera " + entry.id);
                }
            } finally {
                if (rgbaBmp != decoded) rgbaBmp.recycle();
            }
        } finally {
            decoded.recycle();
        }
    }

    private static void onConfigReloaded(VirtualDeviceConfig.Snapshot prev,
                                         VirtualDeviceConfig.Snapshot next) {
        VirtualDeviceConfig.CamerasConfig prevCams = prev != null
                ? prev.cameras : VirtualDeviceConfig.CamerasConfig.emptyDefault();
        VirtualDeviceConfig.CamerasConfig nextCams = next != null
                ? next.cameras : VirtualDeviceConfig.CamerasConfig.emptyDefault();

        handleSlotReload(prevCams.back, nextCams.back);
        handleSlotReload(prevCams.front, nextCams.front);
    }

    private static void handleSlotReload(VirtualDeviceConfig.CameraEntry prev,
                                         VirtualDeviceConfig.CameraEntry next) {
        boolean wasEnabled = prev != null && prev.enabled;
        boolean nowEnabled = next != null && next.enabled;
        String id = next != null ? next.id : (prev != null ? prev.id : "0");

        if (!wasEnabled && nowEnabled) {
            dispatchStatus(CameraFrameworkAccess.STATUS_PRESENT, id);
            return;
        }
        if (wasEnabled && !nowEnabled) {
            disconnectOpenDevice(id);
            dispatchStatus(CameraFrameworkAccess.STATUS_NOT_PRESENT, id);
            return;
        }
        if (wasEnabled && nowEnabled && !prev.geometryEquals(next)) {
            disconnectOpenDevice(id);
            dispatchStatus(CameraFrameworkAccess.STATUS_NOT_PRESENT, id);
            dispatchStatus(CameraFrameworkAccess.STATUS_PRESENT, id);
        }
    }

    private static void disconnectOpenDevice(String cameraId) {
        HostCameraDevice open;
        synchronized (sDevicesLock) {
            open = sOpenDevices.remove(cameraId);
        }
        if (open != null) {
            setSessionOpenBestEffort(open.config().numericId, false);
            open.forceDisconnect();
        }
    }

    private static void dispatchListenerEvent(Runnable task) {
        ExecutorService dispatcher = sListenerDispatcher;
        if (dispatcher == null) return;
        try {
            dispatcher.execute(task);
        } catch (Throwable ignored) {
            // Shutting down during HostCameraService.clear().
        }
    }

    private static void dispatchStatus(int status, String cameraId) {
        dispatchListenerEvent(() -> {
            for (Object listener : sListeners) {
                CameraFrameworkAccess.notifyListenerStatus(listener, status, cameraId);
            }
        });
    }

    private static void dispatchCameraOpened(String cameraId, String pkg) {
        dispatchListenerEvent(() -> {
            for (Object listener : sListeners) {
                CameraFrameworkAccess.notifyListenerStatus(
                        listener, CameraFrameworkAccess.STATUS_NOT_AVAILABLE, cameraId);
                CameraFrameworkAccess.notifyListenerOpened(listener, cameraId, pkg);
            }
        });
    }

    private static void dispatchCameraClosed(String cameraId, boolean present) {
        dispatchListenerEvent(() -> {
            for (Object listener : sListeners) {
                CameraFrameworkAccess.notifyListenerClosed(listener, cameraId);
                if (present) {
                    CameraFrameworkAccess.notifyListenerStatus(
                            listener, CameraFrameworkAccess.STATUS_PRESENT, cameraId);
                }
            }
        });
    }

    private static void onDeviceClosed(String cameraId, HostCameraDevice device) {
        boolean removed;
        synchronized (sDevicesLock) {
            removed = sOpenDevices.remove(cameraId, device);
        }
        if (removed) {
            setSessionOpenBestEffort(device.config().numericId, false);
            boolean stillPresent = VirtualDeviceConfig.get().cameras.getById(cameraId) != null;
            // Notify listeners asynchronously so CameraDeviceImpl.close() (holding mInterfaceLock)
            // never reenters CameraManagerGlobal lock or app AvailabilityCallback synchronously.
            dispatchCameraClosed(cameraId, stillPresent);
        }
    }

    private static void setSessionOpenBestEffort(int cameraId, boolean open) {
        try {
            nativeSetCameraSessionOpen(cameraId, open);
        } catch (Throwable ignored) {}
    }

    private static boolean hasCameraPermission() {
        if (HostPackageManager.applicationPermission(android.Manifest.permission.CAMERA)
                != PackageManager.PERMISSION_GRANTED) {
            return false;
        }
        HostServiceRegistry.ActivityManagerBridge bridge =
                HostServiceRegistry.getActivityManagerBridge();
        HostContext app = bridge != null ? bridge.applicationContext() : null;
        if (app == null) {
            // Standalone service test without an ActivityManager application context.
            return true;
        }
        try {
            PackageInfo info = app.getHostPackageManager().getPackageInfo(
                    app.getPackageName(), PackageManager.GET_PERMISSIONS);
            return info != null && info.requestedPermissions != null
                    && Arrays.asList(info.requestedPermissions)
                            .contains(android.Manifest.permission.CAMERA);
        } catch (Throwable t) {
            return false;
        }
    }

    private static Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
        CameraFrameworkAccess.ensureInitialized();
        String name = method.getName();
        VirtualDeviceConfig.CamerasConfig cams = VirtualDeviceConfig.get().cameras;

        switch (name) {
            case "addListener": {
                if (args != null && args.length >= 1 && args[0] != null) {
                    sListeners.addIfAbsent(args[0]);
                }
                List<VirtualDeviceConfig.CameraEntry> enabled = cams.enabledCameras();
                Object[] statuses = new Object[enabled.size()];
                synchronized (sDevicesLock) {
                    for (int i = 0; i < enabled.size(); i++) {
                        VirtualDeviceConfig.CameraEntry e = enabled.get(i);
                        boolean busy = sOpenDevices.containsKey(e.id);
                        int st = busy
                                ? CameraFrameworkAccess.STATUS_NOT_AVAILABLE
                                : CameraFrameworkAccess.STATUS_PRESENT;
                        String pkg = (busy && sState != null) ? sState.packageName : "";
                        statuses[i] = CameraFrameworkAccess.newCameraStatus(e.id, st, pkg);
                    }
                }
                return CameraFrameworkAccess.newCameraStatusArray(statuses);
            }
            case "removeListener":
                if (args != null && args.length >= 1 && args[0] != null) {
                    sListeners.remove(args[0]);
                }
                return null;
            case "getNumberOfCameras":
                return cams.enabledCameras().size();
            case "getCameraCharacteristics":
            case "getSessionCharacteristics": {
                String camId = (args != null && args.length >= 1) ? (String) args[0] : null;
                VirtualDeviceConfig.CameraEntry entry = requireCamera(cams, camId);
                return CameraCharacteristicsFactory.build(entry);
            }
            case "createDefaultRequest": {
                String camId = (args != null && args.length >= 1) ? (String) args[0] : null;
                int templateId = (args != null && args.length >= 2 && args[1] instanceof Integer)
                        ? (Integer) args[1] : CameraFrameworkAccess.TEMPLATE_PREVIEW;
                VirtualDeviceConfig.CameraEntry entry = requireCamera(cams, camId);
                return CameraRequestTemplates.createDefaultRequest(entry, templateId);
            }
            case "connectDevice": {
                Object callbacks = args[0];
                String camId = (String) args[1];
                VirtualDeviceConfig.CameraEntry entry = requireCamera(cams, camId);
                if (!hasCameraPermission()) {
                    throw CameraFrameworkAccess.serviceSpecific(
                            CameraFrameworkAccess.ERROR_PERMISSION_DENIED,
                            "App does not declare android.permission.CAMERA");
                }

                HostCameraDevice device;
                synchronized (sDevicesLock) {
                    HostCameraDevice existing = sOpenDevices.get(entry.id);
                    if (existing != null && !existing.isClosed()) {
                        throw CameraFrameworkAccess.serviceSpecific(
                                CameraFrameworkAccess.ERROR_CAMERA_IN_USE,
                                "Camera " + entry.id + " is already in use");
                    }
                    device = new HostCameraDevice(entry, callbacks, HostCameraService::onDeviceClosed);
                    sOpenDevices.put(entry.id, device);
                    setSessionOpenBestEffort(entry.numericId, true);
                }
                String pkg = sState != null ? sState.packageName : "";
                dispatchCameraOpened(entry.id, pkg);
                return HostServiceRegistry.createLocalAidlInterface(
                        "android.hardware.camera2.ICameraDeviceUser", device);
            }
            case "getConcurrentCameraIds":
                return CameraFrameworkAccess.emptyConcurrentCameraIds();
            case "isConcurrentSessionConfigurationSupported":
            case "isHiddenPhysicalCamera":
                return Boolean.FALSE;
            case "isSessionConfigurationWithParametersSupported": {
                String camId = (String) args[0];
                VirtualDeviceConfig.CameraEntry entry = requireCamera(cams, camId);
                SessionConfiguration sc = (SessionConfiguration) args[2];
                if (sc == null || sc.getSessionType() != SessionConfiguration.SESSION_REGULAR
                        || sc.getInputConfiguration() != null) {
                    return Boolean.FALSE;
                }
                return HostCameraDevice.validateOutputConfigs(sc.getOutputConfigurations(), entry);
            }
            case "setTorchMode":
            case "turnOnTorchWithStrengthLevel":
            case "getTorchStrengthLevel":
                throw CameraFrameworkAccess.serviceSpecific(
                        CameraFrameworkAccess.ERROR_ILLEGAL_ARGUMENT,
                        "Virtual camera has no flash unit");
            case "notifyDeviceStateChange":
            case "notifyDisplayConfigurationChange":
            case "notifySystemEvent":
            case "warmUp":
            case "injectSessionParams":
            case "injectSessionParamsN":
                return null;
            case "getCameraVendorTagDescriptor":
            case "getCameraVendorTagCache":
                return null;
            default:
                return HostServiceRegistry.UNHANDLED;
        }
    }

    private static VirtualDeviceConfig.CameraEntry requireCamera(VirtualDeviceConfig.CamerasConfig cams,
                                                                 String cameraId) {
        VirtualDeviceConfig.CameraEntry entry = cams != null ? cams.getById(cameraId) : null;
        if (entry == null) {
            throw CameraFrameworkAccess.serviceSpecific(
                    CameraFrameworkAccess.ERROR_ILLEGAL_ARGUMENT,
                    "Unknown or disabled camera ID: " + cameraId);
        }
        return entry;
    }
}
