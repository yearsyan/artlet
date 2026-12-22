package dev.artlet.services.camera;

import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.CaptureResult;
import android.os.ParcelFileDescriptor;
import android.util.Size;

import java.lang.reflect.Array;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.Collection;

/**
 * Centralized cached reflection bridge to Android 17 hidden Camera2 framework classes.
 * Keeps artlet-framework.jar compilable against public Android SDK android.jar while
 * returning authentic framework objects to CameraManager and CameraDeviceImpl.
 */
public final class CameraFrameworkAccess {
    // ICameraService error codes (android.hardware.ICameraService)
    public static final int ERROR_PERMISSION_DENIED = 1;
    public static final int ERROR_ALREADY_EXISTS = 2;
    public static final int ERROR_ILLEGAL_ARGUMENT = 3;
    public static final int ERROR_DISCONNECTED = 4;
    public static final int ERROR_TIMED_OUT = 5;
    public static final int ERROR_DISABLED = 6;
    public static final int ERROR_CAMERA_IN_USE = 7;
    public static final int ERROR_MAX_CAMERAS_IN_USE = 8;
    public static final int ERROR_INVALID_OPERATION = 10;

    // ICameraServiceListener status codes
    public static final int STATUS_NOT_AVAILABLE = -2;
    public static final int STATUS_NOT_PRESENT = 0;
    public static final int STATUS_PRESENT = 1;
    public static final int TORCH_STATUS_NOT_AVAILABLE = 0;

    // ICameraDeviceCallbacks error codes
    public static final int ERROR_CAMERA_DISCONNECTED = 0;
    public static final int ERROR_CAMERA_DEVICE = 1;
    public static final int ERROR_CAMERA_REQUEST = 3;
    public static final int ERROR_CAMERA_BUFFER = 5;

    // ICameraDeviceUser template IDs
    public static final int TEMPLATE_PREVIEW = 1;
    public static final int TEMPLATE_STILL_CAPTURE = 2;
    public static final int TEMPLATE_RECORD = 3;
    public static final int TEMPLATE_VIDEO_SNAPSHOT = 4;
    public static final int TEMPLATE_ZERO_SHUTTER_LAG = 5;
    public static final int TEMPLATE_MANUAL = 6;

    // Internal HAL formats used in StreamConfiguration arrays
    public static final int HAL_FORMAT_RGBA_8888 = 0x01;
    public static final int HAL_FORMAT_BLOB = 0x21;
    public static final int HAL_FORMAT_PRIVATE = 0x22;
    public static final int HAL_FORMAT_YUV_420_888 = 0x23;
    public static final int HAL_DATASPACE_JFIF = (2 << 16) | (3 << 22) | (1 << 27);

    private static volatile boolean sInitAttempted = false;
    private static volatile Throwable sInitError = null;

    private static Class<?> sCameraStatusCls;
    private static Constructor<?> sCameraStatusCtor;
    private static Field sCsCameraId, sCsDeviceId, sCsStatus, sCsUnavailable, sCsClientPkg;

    private static Class<?> sMetaNativeCls;
    private static Constructor<?> sMetaCtorEmpty;
    private static Constructor<?> sMetaCtorCopy;
    private static Method sMetaSetChar, sMetaSetReq, sMetaSetRes;
    private static Method sMetaGetReq;
    private static Method sMetaWriteValues, sMetaGetTag, sMetaSetCameraId;

    private static Class<?> sMetaInfoCls;
    private static Method sMetaInfoOfMetadata;

    private static Class<?> sExtrasCls;
    private static Constructor<?> sExtrasCtor;
    private static Field sExtrasMultiResField;
    private static Object sEmptyMultiResStartInfo;

    private static Class<?> sPhysicalResultCls;
    private static Object sEmptyPhysicalResults;

    private static Class<?> sSubmitInfoCls;
    private static Constructor<?> sSubmitInfoCtor;

    private static Class<?> sConcurrentComboCls;
    private static Object sEmptyConcurrentCombos;

    private static Class<?> sSessionAndIdsCls;
    private static Field sSasiDelta, sSasiDeletedStreams, sSasiDeletedInput;

    private static Class<?> sOutInIdsCls;
    private static Constructor<?> sOutInIdsCtor;
    private static Field sOiiOutputs, sOiiInput, sOiiOffline;

    private static Class<?> sMqDescCls;
    private static Constructor<?> sMqDescCtor;
    private static Field sMqGrantors, sMqHandle, sMqQuantum, sMqFlags;
    private static Object sEmptyGrantors;
    private static Class<?> sNativeHandleCls;
    private static Constructor<?> sNativeHandleCtor;
    private static Field sNhFds, sNhInts;

    private static Class<?> sServiceSpecificExCls;
    private static Constructor<?> sServiceSpecificExCtor;

    private static Method sCaptureReqGetTargets;
    private static Method sCaptureReqGetNativeCopy;

    private static Method sCbOnCaptureStarted, sCbOnResultReceived, sCbOnDeviceError;
    private static Method sCbOnDeviceIdle, sCbOnPrepared, sCbOnRequestQueueEmpty;

    private static Method sListenerOnStatusChanged, sListenerOnCameraOpened, sListenerOnCameraClosed;

    private CameraFrameworkAccess() {}

    public static synchronized void ensureInitialized() {
        if (sInitAttempted) {
            if (sInitError != null) {
                throw new IllegalStateException("CameraFrameworkAccess initialization failed", sInitError);
            }
            return;
        }
        sInitAttempted = true;
        try {
            sCameraStatusCls = Class.forName("android.hardware.CameraStatus");
            sCameraStatusCtor = sCameraStatusCls.getDeclaredConstructor();
            sCameraStatusCtor.setAccessible(true);
            sCsCameraId = sCameraStatusCls.getField("cameraId");
            sCsDeviceId = sCameraStatusCls.getField("deviceId");
            sCsStatus = sCameraStatusCls.getField("status");
            sCsUnavailable = sCameraStatusCls.getField("unavailablePhysicalCameras");
            sCsClientPkg = sCameraStatusCls.getField("clientPackage");

            sMetaNativeCls = Class.forName("android.hardware.camera2.impl.CameraMetadataNative");
            sMetaCtorEmpty = sMetaNativeCls.getDeclaredConstructor();
            sMetaCtorEmpty.setAccessible(true);
            sMetaCtorCopy = sMetaNativeCls.getDeclaredConstructor(sMetaNativeCls);
            sMetaCtorCopy.setAccessible(true);
            sMetaSetChar = sMetaNativeCls.getMethod("set", CameraCharacteristics.Key.class, Object.class);
            sMetaSetReq = sMetaNativeCls.getMethod("set", CaptureRequest.Key.class, Object.class);
            sMetaSetRes = sMetaNativeCls.getMethod("set", CaptureResult.Key.class, Object.class);
            sMetaGetReq = sMetaNativeCls.getMethod("get", CaptureRequest.Key.class);
            sMetaWriteValues = sMetaNativeCls.getMethod("writeValues", int.class, byte[].class);
            sMetaGetTag = sMetaNativeCls.getMethod("getTag", String.class);
            sMetaSetCameraId = sMetaNativeCls.getMethod("setCameraId", int.class);

            sMetaInfoCls = Class.forName("android.hardware.camera2.CameraMetadataInfo");
            sMetaInfoOfMetadata = sMetaInfoCls.getMethod("metadata", sMetaNativeCls);

            sExtrasCls = Class.forName("android.hardware.camera2.impl.CaptureResultExtras");
            sExtrasCtor = sExtrasCls.getDeclaredConstructor(
                    int.class, int.class, int.class, int.class,
                    long.class, int.class, int.class, String.class,
                    long.class, long.class, long.class, boolean.class, long.class);
            sExtrasCtor.setAccessible(true);
            try {
                sExtrasMultiResField = sExtrasCls.getDeclaredField("multiResConcurrentReadersStartInfo");
                sExtrasMultiResField.setAccessible(true);
                Class<?> multiResCls = Class.forName(
                        "android.hardware.camera2.impl.MultiResConcurrentReadersStartInfo");
                sEmptyMultiResStartInfo = Array.newInstance(multiResCls, 0);
            } catch (ClassNotFoundException | NoSuchFieldException ignored) {
                sExtrasMultiResField = null;
                sEmptyMultiResStartInfo = null;
            }

            sPhysicalResultCls = Class.forName("android.hardware.camera2.impl.PhysicalCaptureResultInfo");
            sEmptyPhysicalResults = Array.newInstance(sPhysicalResultCls, 0);

            sSubmitInfoCls = Class.forName("android.hardware.camera2.utils.SubmitInfo");
            sSubmitInfoCtor = sSubmitInfoCls.getDeclaredConstructor(int.class, long.class);
            sSubmitInfoCtor.setAccessible(true);

            sConcurrentComboCls = Class.forName(
                    "android.hardware.camera2.utils.ConcurrentCameraIdCombination");
            sEmptyConcurrentCombos = Array.newInstance(sConcurrentComboCls, 0);

            sSessionAndIdsCls = Class.forName(
                    "android.hardware.camera2.utils.SessionConfigurationAndStreamIds");
            sSasiDelta = sSessionAndIdsCls.getField("sessionConfigurationDelta");
            sSasiDeletedStreams = sSessionAndIdsCls.getField("deletedStreamIds");
            sSasiDeletedInput = sSessionAndIdsCls.getField("deletedInputStreamId");

            sOutInIdsCls = Class.forName(
                    "android.hardware.camera2.utils.OutputAndInputStreamIds");
            sOutInIdsCtor = sOutInIdsCls.getDeclaredConstructor();
            sOutInIdsCtor.setAccessible(true);
            sOiiOutputs = sOutInIdsCls.getField("outputStreamIds");
            sOiiInput = sOutInIdsCls.getField("inputStreamId");
            sOiiOffline = sOutInIdsCls.getField("offlineStreamIds");

            sMqDescCls = Class.forName("android.hardware.common.fmq.MQDescriptor");
            sMqDescCtor = sMqDescCls.getDeclaredConstructor();
            sMqDescCtor.setAccessible(true);
            sMqGrantors = sMqDescCls.getField("grantors");
            sMqHandle = sMqDescCls.getField("handle");
            sMqQuantum = sMqDescCls.getField("quantum");
            sMqFlags = sMqDescCls.getField("flags");
            Class<?> grantorCls = Class.forName("android.hardware.common.fmq.GrantorDescriptor");
            sEmptyGrantors = Array.newInstance(grantorCls, 0);
            sNativeHandleCls = Class.forName("android.hardware.common.NativeHandle");
            sNativeHandleCtor = sNativeHandleCls.getDeclaredConstructor();
            sNativeHandleCtor.setAccessible(true);
            sNhFds = sNativeHandleCls.getField("fds");
            sNhInts = sNativeHandleCls.getField("ints");

            sServiceSpecificExCls = Class.forName("android.os.ServiceSpecificException");
            sServiceSpecificExCtor = sServiceSpecificExCls.getDeclaredConstructor(int.class, String.class);
            sServiceSpecificExCtor.setAccessible(true);

            sCaptureReqGetTargets = CaptureRequest.class.getMethod("getTargets");
            sCaptureReqGetNativeCopy = CaptureRequest.class.getMethod("getNativeCopy");

            Class<?> cbCls = Class.forName("android.hardware.camera2.ICameraDeviceCallbacks");
            sCbOnCaptureStarted = cbCls.getMethod("onCaptureStarted", sExtrasCls, long.class);
            sCbOnResultReceived = cbCls.getMethod("onResultReceived",
                    sMetaInfoCls, sExtrasCls, sEmptyPhysicalResults.getClass());
            sCbOnDeviceError = cbCls.getMethod("onDeviceError", int.class, sExtrasCls);
            sCbOnDeviceIdle = cbCls.getMethod("onDeviceIdle");
            sCbOnPrepared = cbCls.getMethod("onPrepared", int.class);
            sCbOnRequestQueueEmpty = cbCls.getMethod("onRequestQueueEmpty");

            Class<?> lCls = Class.forName("android.hardware.ICameraServiceListener");
            sListenerOnStatusChanged = lCls.getMethod("onStatusChanged", int.class, String.class, int.class);
            sListenerOnCameraOpened = lCls.getMethod("onCameraOpened", String.class, String.class, int.class);
            sListenerOnCameraClosed = lCls.getMethod("onCameraClosed", String.class, int.class);
        } catch (Throwable t) {
            sInitError = t;
            throw new IllegalStateException("CameraFrameworkAccess initialization failed", t);
        }
    }

    public static RuntimeException serviceSpecific(int errorCode, String message) {
        ensureInitialized();
        try {
            return (RuntimeException) sServiceSpecificExCtor.newInstance(errorCode, message);
        } catch (Throwable t) {
            return new IllegalStateException("Camera service error " + errorCode + ": " + message, t);
        }
    }

    public static Object newCameraStatus(String cameraId, int status, String clientPackage) {
        ensureInitialized();
        try {
            Object cs = sCameraStatusCtor.newInstance();
            sCsCameraId.set(cs, cameraId);
            sCsDeviceId.setInt(cs, 0);
            sCsStatus.setInt(cs, status);
            sCsUnavailable.set(cs, new String[0]);
            sCsClientPkg.set(cs, clientPackage != null ? clientPackage : "");
            return cs;
        } catch (Throwable t) {
            throw new IllegalStateException("Failed to create CameraStatus", t);
        }
    }

    public static Object newCameraStatusArray(Object[] items) {
        ensureInitialized();
        Object arr = Array.newInstance(sCameraStatusCls, items.length);
        for (int i = 0; i < items.length; i++) {
            Array.set(arr, i, items[i]);
        }
        return arr;
    }

    public static Object emptyConcurrentCameraIds() {
        ensureInitialized();
        return sEmptyConcurrentCombos;
    }

    public static Object newEmptyMqDescriptor() {
        ensureInitialized();
        try {
            Object nh = sNativeHandleCtor.newInstance();
            sNhFds.set(nh, new ParcelFileDescriptor[0]);
            sNhInts.set(nh, new int[0]);
            Object mq = sMqDescCtor.newInstance();
            sMqGrantors.set(mq, sEmptyGrantors);
            sMqHandle.set(mq, nh);
            sMqQuantum.setInt(mq, 1);
            sMqFlags.setInt(mq, 0);
            return mq;
        } catch (Throwable t) {
            throw new IllegalStateException("Failed to create MQDescriptor", t);
        }
    }

    public static Object newMetadataNative() {
        ensureInitialized();
        try {
            return sMetaCtorEmpty.newInstance();
        } catch (Throwable t) {
            throw new IllegalStateException("Failed to allocate CameraMetadataNative", t);
        }
    }

    public static Object copyMetadataNative(Object src) {
        ensureInitialized();
        try {
            return sMetaCtorCopy.newInstance(src);
        } catch (Throwable t) {
            throw new IllegalStateException("Failed to copy CameraMetadataNative", t);
        }
    }

    public static void setCameraId(Object meta, int cameraId) {
        try {
            sMetaSetCameraId.invoke(meta, cameraId);
        } catch (Throwable ignored) {}
    }

    public static int getTag(String keyName) {
        ensureInitialized();
        try {
            return (Integer) sMetaGetTag.invoke(null, keyName);
        } catch (Throwable t) {
            throw new IllegalArgumentException("Unknown metadata tag: " + keyName, t);
        }
    }

    public static <T> void set(Object meta, CameraCharacteristics.Key<T> key, T value) {
        if (key == null || value == null) return;
        try {
            sMetaSetChar.invoke(meta, key, value);
        } catch (Throwable t) {
            throw unwrap("set(" + key.getName() + ")", t);
        }
    }

    public static <T> void set(Object meta, CaptureRequest.Key<T> key, T value) {
        if (key == null || value == null) return;
        try {
            sMetaSetReq.invoke(meta, key, value);
        } catch (Throwable t) {
            throw unwrap("set(" + key.getName() + ")", t);
        }
    }

    public static <T> void set(Object meta, CaptureResult.Key<T> key, T value) {
        if (key == null || value == null) return;
        try {
            sMetaSetRes.invoke(meta, key, value);
        } catch (Throwable t) {
            throw unwrap("set(" + key.getName() + ")", t);
        }
    }

    @SuppressWarnings("unchecked")
    public static <T> T get(Object meta, CaptureRequest.Key<T> key) {
        if (meta == null || key == null) return null;
        try {
            return (T) sMetaGetReq.invoke(meta, key);
        } catch (Throwable ignored) {
            return null;
        }
    }

    public static void writeIntArray(Object meta, String keyName, int[] values) {
        int tag = getTag(keyName);
        ByteBuffer buf = ByteBuffer.allocate(values.length * 4).order(ByteOrder.nativeOrder());
        for (int v : values) buf.putInt(v);
        writeRaw(meta, tag, buf.array());
    }

    public static void writeLongArray(Object meta, String keyName, long[] values) {
        int tag = getTag(keyName);
        ByteBuffer buf = ByteBuffer.allocate(values.length * 8).order(ByteOrder.nativeOrder());
        for (long v : values) buf.putLong(v);
        writeRaw(meta, tag, buf.array());
    }

    public static void writeByteArray(Object meta, String keyName, byte[] values) {
        int tag = getTag(keyName);
        writeRaw(meta, tag, values);
    }

    private static void writeRaw(Object meta, int tag, byte[] bytes) {
        try {
            sMetaWriteValues.invoke(meta, tag, bytes);
        } catch (Throwable t) {
            throw unwrap("writeValues(0x" + Integer.toHexString(tag) + ")", t);
        }
    }

    public static Object newSubmitInfo(int requestId, long lastFrameNumber) {
        ensureInitialized();
        try {
            return sSubmitInfoCtor.newInstance(requestId, lastFrameNumber);
        } catch (Throwable t) {
            throw new IllegalStateException("Failed to create SubmitInfo", t);
        }
    }

    public static Object newCaptureResultExtras(int requestId,
                                                int subsequenceId,
                                                int afTriggerId,
                                                int precaptureTriggerId,
                                                long frameNumber,
                                                int partialResultCount,
                                                int errorStreamId,
                                                long lastCompletedRegularFrameNumber) {
        ensureInitialized();
        try {
            Object extras = sExtrasCtor.newInstance(
                    requestId,
                    subsequenceId,
                    afTriggerId,
                    precaptureTriggerId,
                    frameNumber,
                    partialResultCount,
                    errorStreamId,
                    null,
                    lastCompletedRegularFrameNumber,
                    -1L,
                    -1L,
                    Boolean.FALSE,
                    0L);
            if (sExtrasMultiResField != null && sEmptyMultiResStartInfo != null) {
                sExtrasMultiResField.set(extras, sEmptyMultiResStartInfo);
            }
            return extras;
        } catch (Throwable t) {
            throw new IllegalStateException("Failed to create CaptureResultExtras", t);
        }
    }

    public static Object newOutputAndInputStreamIds(int[] outputStreamIds) {
        ensureInitialized();
        try {
            Object out = sOutInIdsCtor.newInstance();
            sOiiOutputs.set(out, outputStreamIds != null ? outputStreamIds : new int[0]);
            sOiiInput.setInt(out, -1);
            sOiiOffline.set(out, new int[0]);
            return out;
        } catch (Throwable t) {
            throw new IllegalStateException("Failed to create OutputAndInputStreamIds", t);
        }
    }

    public static Object getSessionDelta(Object sessionAndIds) {
        try {
            return sSasiDelta.get(sessionAndIds);
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        }
    }

    public static int[] getDeletedStreamIds(Object sessionAndIds) {
        try {
            int[] arr = (int[]) sSasiDeletedStreams.get(sessionAndIds);
            return arr != null ? arr : new int[0];
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        }
    }

    public static int getDeletedInputStreamId(Object sessionAndIds) {
        try {
            return sSasiDeletedInput.getInt(sessionAndIds);
        } catch (Throwable t) {
            return -1;
        }
    }

    @SuppressWarnings("unchecked")
    public static Collection<android.view.Surface> getCaptureRequestTargets(CaptureRequest req) {
        ensureInitialized();
        try {
            return (Collection<android.view.Surface>) sCaptureReqGetTargets.invoke(req);
        } catch (Throwable t) {
            throw unwrap("CaptureRequest.getTargets", t);
        }
    }

    public static Object copyCaptureRequestMetadata(CaptureRequest req) {
        ensureInitialized();
        try {
            return sCaptureReqGetNativeCopy.invoke(req);
        } catch (Throwable t) {
            throw unwrap("CaptureRequest.getNativeCopy", t);
        }
    }

    public static void invokeOnCaptureStarted(Object callbacks, Object extras, long timestampNs) {
        if (callbacks == null) return;
        try {
            sCbOnCaptureStarted.invoke(callbacks, extras, timestampNs);
        } catch (Throwable t) {
            System.err.println("[Artlet][Camera] onCaptureStarted error: " + rootCause(t));
        }
    }

    public static void invokeOnResultReceived(Object callbacks, Object resultMeta, Object extras) {
        if (callbacks == null) return;
        try {
            Object info = sMetaInfoOfMetadata.invoke(null, resultMeta);
            sCbOnResultReceived.invoke(callbacks, info, extras, sEmptyPhysicalResults);
        } catch (Throwable t) {
            System.err.println("[Artlet][Camera] onResultReceived error: " + rootCause(t));
        }
    }

    public static void invokeOnDeviceError(Object callbacks, int errorCode, Object extras) {
        if (callbacks == null) return;
        try {
            sCbOnDeviceError.invoke(callbacks, errorCode, extras);
        } catch (Throwable t) {
            System.err.println("[Artlet][Camera] onDeviceError error: " + rootCause(t));
        }
    }

    public static void invokeOnDeviceIdle(Object callbacks) {
        if (callbacks == null) return;
        try {
            sCbOnDeviceIdle.invoke(callbacks);
        } catch (Throwable t) {
            System.err.println("[Artlet][Camera] onDeviceIdle error: " + rootCause(t));
        }
    }

    public static void invokeOnPrepared(Object callbacks, int streamId) {
        if (callbacks == null) return;
        try {
            sCbOnPrepared.invoke(callbacks, streamId);
        } catch (Throwable t) {
            System.err.println("[Artlet][Camera] onPrepared error: " + rootCause(t));
        }
    }

    public static void invokeOnRequestQueueEmpty(Object callbacks) {
        if (callbacks == null) return;
        try {
            sCbOnRequestQueueEmpty.invoke(callbacks);
        } catch (Throwable t) {
            System.err.println("[Artlet][Camera] onRequestQueueEmpty error: " + rootCause(t));
        }
    }

    public static void notifyListenerStatus(Object listener, int status, String cameraId) {
        if (listener == null) return;
        try {
            sListenerOnStatusChanged.invoke(listener, status, cameraId, 0);
        } catch (Throwable ignored) {}
    }

    public static void notifyListenerOpened(Object listener, String cameraId, String pkg) {
        if (listener == null) return;
        try {
            sListenerOnCameraOpened.invoke(listener, cameraId, pkg != null ? pkg : "", 0);
        } catch (Throwable ignored) {}
    }

    public static void notifyListenerClosed(Object listener, String cameraId) {
        if (listener == null) return;
        try {
            sListenerOnCameraClosed.invoke(listener, cameraId, 0);
        } catch (Throwable ignored) {}
    }

    public static Size sizeOf(int w, int h) {
        return new Size(w, h);
    }

    private static RuntimeException unwrap(String op, Throwable t) {
        Throwable c = rootCause(t);
        if (c instanceof RuntimeException) return (RuntimeException) c;
        return new IllegalStateException("CameraFrameworkAccess." + op + " failed", c);
    }

    private static Throwable rootCause(Throwable t) {
        if (t instanceof InvocationTargetException && t.getCause() != null) {
            return t.getCause();
        }
        return t;
    }
}
