package dev.artlet.services.camera;

import android.graphics.Bitmap;
import android.graphics.Matrix;
import android.graphics.Rect;
import android.hardware.camera2.CameraMetadata;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.CaptureResult;
import android.hardware.camera2.params.OutputConfiguration;
import android.hardware.camera2.params.SessionConfiguration;
import android.os.SystemClock;
import android.util.Range;
import android.util.Size;
import android.view.Surface;

import dev.artlet.services.HostServiceRegistry;
import dev.artlet.services.VirtualDeviceConfig;

import java.io.ByteArrayOutputStream;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.nio.ByteBuffer;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Collection;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicLong;

/**
 * In-process android.hardware.camera2.ICameraDeviceUser implementation backed by
 * static/host-configured frame sources and real ImageReader / Preview surface routing.
 *
 * Threading invariant (deadlock-free with CameraDeviceImpl.mInterfaceLock):
 *   - Synchronous ICameraDeviceUser calls never deliver ICameraDeviceCallbacks inline
 *     and never wait on callback completion.
 *   - One serialized capture worker performs timing, frame delivery, and bookkeeping.
 *   - One separate ordered single-thread callback dispatcher invokes ICameraDeviceCallbacks.
 */
public final class HostCameraDevice implements InvocationHandler {
    public interface CloseObserver {
        void onDeviceClosed(String cameraId, HostCameraDevice device);
    }

    private static final class StreamEntry {
        final int streamId;
        final List<Surface> surfaces;
        final List<Long> surfaceIds;
        final int width;
        final int height;
        final int halFormat;
        final int dataspace;
        final boolean isImageReader;

        StreamEntry(int streamId, List<Surface> surfaces, List<Long> surfaceIds,
                    int width, int height, int halFormat, int dataspace, boolean isImageReader) {
            this.streamId = streamId;
            this.surfaces = surfaces;
            this.surfaceIds = surfaceIds;
            this.width = width;
            this.height = height;
            this.halFormat = halFormat;
            this.dataspace = dataspace;
            this.isImageReader = isImageReader;
        }
    }

    private static final class TargetSnapshot {
        final int streamId;
        final Surface surface;
        final int width;
        final int height;
        final int halFormat;

        TargetSnapshot(int streamId, Surface surface, int width, int height, int halFormat) {
            this.streamId = streamId;
            this.surface = surface;
            this.width = width;
            this.height = height;
            this.halFormat = halFormat;
        }
    }

    private static final class RequestSnapshot {
        final List<TargetSnapshot> targets;
        final int controlMode;
        final int captureIntent;
        final int aeMode;
        final int aeAntibanding;
        final int aeComp;
        final boolean aeLock;
        final int aePrecaptureTrigger;
        final Range<Integer> aeFpsRange;
        final int afMode;
        final int afTrigger;
        final int awbMode;
        final boolean awbLock;
        final int effectMode;
        final int sceneMode;
        final int videoStabMode;
        final boolean enableZsl;
        final float zoomRatio;
        final Rect cropRegion;
        final int flashMode;
        final byte jpegQuality;
        final int jpegOrientation;
        final byte jpegThumbQuality;
        final Size jpegThumbSize;

        RequestSnapshot(List<TargetSnapshot> targets, Object meta, VirtualDeviceConfig.CameraEntry cfg) {
            this.targets = targets;
            int fps = cfg.fps > 0 ? cfg.fps : 30;
            this.controlMode = optInt(meta, CaptureRequest.CONTROL_MODE, CameraMetadata.CONTROL_MODE_AUTO);
            this.captureIntent = optInt(meta, CaptureRequest.CONTROL_CAPTURE_INTENT,
                    CameraMetadata.CONTROL_CAPTURE_INTENT_PREVIEW);
            this.aeMode = optInt(meta, CaptureRequest.CONTROL_AE_MODE, CameraMetadata.CONTROL_AE_MODE_ON);
            this.aeAntibanding = optInt(meta, CaptureRequest.CONTROL_AE_ANTIBANDING_MODE,
                    CameraMetadata.CONTROL_AE_ANTIBANDING_MODE_AUTO);
            this.aeComp = optInt(meta, CaptureRequest.CONTROL_AE_EXPOSURE_COMPENSATION, 0);
            this.aeLock = optBool(meta, CaptureRequest.CONTROL_AE_LOCK, false);
            this.aePrecaptureTrigger = optInt(meta, CaptureRequest.CONTROL_AE_PRECAPTURE_TRIGGER,
                    CameraMetadata.CONTROL_AE_PRECAPTURE_TRIGGER_IDLE);
            Range<Integer> r = CameraFrameworkAccess.get(meta, CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE);
            this.aeFpsRange = r != null ? r : new Range<>(fps, fps);
            int defAf = cfg.front
                    ? CameraMetadata.CONTROL_AF_MODE_OFF
                    : CameraMetadata.CONTROL_AF_MODE_CONTINUOUS_PICTURE;
            this.afMode = optInt(meta, CaptureRequest.CONTROL_AF_MODE, defAf);
            this.afTrigger = optInt(meta, CaptureRequest.CONTROL_AF_TRIGGER,
                    CameraMetadata.CONTROL_AF_TRIGGER_IDLE);
            this.awbMode = optInt(meta, CaptureRequest.CONTROL_AWB_MODE, CameraMetadata.CONTROL_AWB_MODE_AUTO);
            this.awbLock = optBool(meta, CaptureRequest.CONTROL_AWB_LOCK, false);
            this.effectMode = optInt(meta, CaptureRequest.CONTROL_EFFECT_MODE, CameraMetadata.CONTROL_EFFECT_MODE_OFF);
            this.sceneMode = optInt(meta, CaptureRequest.CONTROL_SCENE_MODE, CameraMetadata.CONTROL_SCENE_MODE_DISABLED);
            this.videoStabMode = optInt(meta, CaptureRequest.CONTROL_VIDEO_STABILIZATION_MODE,
                    CameraMetadata.CONTROL_VIDEO_STABILIZATION_MODE_OFF);
            this.enableZsl = optBool(meta, CaptureRequest.CONTROL_ENABLE_ZSL, false);

            Float zr = CameraFrameworkAccess.get(meta, CaptureRequest.CONTROL_ZOOM_RATIO);
            float z = (zr != null && !Float.isNaN(zr) && zr >= 1.0f)
                    ? Math.min(zr, CameraCharacteristicsFactory.MAX_DIGITAL_ZOOM) : 1.0f;
            this.zoomRatio = z;

            Rect full = new Rect(0, 0, cfg.width, cfg.height);
            Rect reqCrop = CameraFrameworkAccess.get(meta, CaptureRequest.SCALER_CROP_REGION);
            if (z > 1.001f) {
                int cw = Math.max(2, Math.round(cfg.width / z));
                int ch = Math.max(2, Math.round(cfg.height / z));
                int cl = (cfg.width - cw) / 2;
                int ct = (cfg.height - ch) / 2;
                this.cropRegion = new Rect(cl, ct, cl + cw, ct + ch);
            } else if (reqCrop != null && reqCrop.width() > 0 && reqCrop.height() > 0) {
                Rect clamped = new Rect(
                        Math.max(0, Math.min(reqCrop.left, cfg.width - 1)),
                        Math.max(0, Math.min(reqCrop.top, cfg.height - 1)),
                        Math.max(1, Math.min(reqCrop.right, cfg.width)),
                        Math.max(1, Math.min(reqCrop.bottom, cfg.height)));
                this.cropRegion = (clamped.width() > 0 && clamped.height() > 0) ? clamped : full;
            } else {
                this.cropRegion = full;
            }

            this.flashMode = optInt(meta, CaptureRequest.FLASH_MODE, CameraMetadata.FLASH_MODE_OFF);
            Byte jq = CameraFrameworkAccess.get(meta, CaptureRequest.JPEG_QUALITY);
            this.jpegQuality = (jq != null && jq > 0 && jq <= 100) ? jq : (byte) 95;
            this.jpegOrientation = optInt(meta, CaptureRequest.JPEG_ORIENTATION, 0);
            Byte jtq = CameraFrameworkAccess.get(meta, CaptureRequest.JPEG_THUMBNAIL_QUALITY);
            this.jpegThumbQuality = (jtq != null && jtq > 0 && jtq <= 100) ? jtq : (byte) 90;
            Size jts = CameraFrameworkAccess.get(meta, CaptureRequest.JPEG_THUMBNAIL_SIZE);
            this.jpegThumbSize = jts != null ? jts : new Size(160, 120);
        }

        private static int optInt(Object meta, CaptureRequest.Key<Integer> key, int def) {
            Integer v = CameraFrameworkAccess.get(meta, key);
            return v != null ? v : def;
        }

        private static boolean optBool(Object meta, CaptureRequest.Key<Boolean> key, boolean def) {
            Boolean v = CameraFrameworkAccess.get(meta, key);
            return v != null ? v : def;
        }
    }

    private static final class QueuedCapture {
        final int requestId;
        final int subsequenceId;
        final long frameNumber;
        final RequestSnapshot request;
        final boolean repeating;

        QueuedCapture(int requestId, int subsequenceId, long frameNumber,
                      RequestSnapshot request, boolean repeating) {
            this.requestId = requestId;
            this.subsequenceId = subsequenceId;
            this.frameNumber = frameNumber;
            this.request = request;
            this.repeating = repeating;
        }
    }

    private static final class RepeatingSequence {
        final int requestId;
        final List<RequestSnapshot> requests;
        long lastAssignedFrameNumber = -1L;

        RepeatingSequence(int requestId, List<RequestSnapshot> requests) {
            this.requestId = requestId;
            this.requests = requests;
        }
    }

    private static final AtomicInteger sDeviceCounter = new AtomicInteger(1);

    // Private host-confined camera frame routing JNI hooks registered by art_jni.cpp.
    private static native long nativeResolveCameraSurface(Surface surface, int[] outInfo5);
    private static native int nativeDeliverCameraFrame(int cameraId,
                                                       Surface surface,
                                                       int targetWidth,
                                                       int targetHeight,
                                                       int cropLeft,
                                                       int cropTop,
                                                       int cropRight,
                                                       int cropBottom,
                                                       int sensorWidth,
                                                       int sensorHeight,
                                                       long timestampNs);
    private static native byte[] nativeCopyCameraCroppedRgba(int cameraId,
                                                             int dstWidth,
                                                             int dstHeight,
                                                             int cropLeft,
                                                             int cropTop,
                                                             int cropRight,
                                                             int cropBottom,
                                                             int sensorWidth,
                                                             int sensorHeight);
    private static native boolean nativeDeliverCameraJpeg(Surface surface,
                                                          byte[] jpegBytes,
                                                          int width,
                                                          int height,
                                                          long timestampNs);

    private final VirtualDeviceConfig.CameraEntry mConfig;
    private final Object mCallbacks;
    private final CloseObserver mCloseObserver;
    private final Camera3AState m3A;
    private final Object mLock = new Object();

    private final Map<Integer, StreamEntry> mActiveStreams = new LinkedHashMap<>();
    private Map<Integer, StreamEntry> mStagingStreams = null;
    private int mNextStreamId = 1;

    private int mNextRequestId = 1;
    private long mNextFrameNumber = 0L;
    private long mLastCompletedFrameNumber = -1L;
    private final ArrayDeque<QueuedCapture> mSingleQueue = new ArrayDeque<>();
    private RepeatingSequence mRepeating = null;
    private boolean mInFlight = false;
    private boolean mWasIdle = true;
    private volatile boolean mClosed = false;
    private boolean mDisconnectNotified = false;
    private final AtomicLong mDeviceGeneration = new AtomicLong(1L);
    private int mAudioRestriction = 0;

    private final Thread mCaptureWorker;
    private final ExecutorService mCallbackDispatcher;

    public HostCameraDevice(VirtualDeviceConfig.CameraEntry config,
                            Object callbacks,
                            CloseObserver closeObserver) {
        mConfig = config;
        mCallbacks = callbacks;
        mCloseObserver = closeObserver;
        m3A = new Camera3AState(config.front);
        int devNum = sDeviceCounter.getAndIncrement();

        mCallbackDispatcher = Executors.newSingleThreadExecutor(r -> {
            Thread t = new Thread(r, "ArtletCamCb-" + config.id + "-" + devNum);
            t.setDaemon(true);
            return t;
        });

        mCaptureWorker = new Thread(this::captureLoop, "ArtletCamWorker-" + config.id + "-" + devNum);
        mCaptureWorker.setDaemon(true);
        mCaptureWorker.start();
    }

    public String cameraId() {
        return mConfig.id;
    }

    public VirtualDeviceConfig.CameraEntry config() {
        return mConfig;
    }

    public boolean isClosed() {
        return mClosed;
    }

    public void forceDisconnect() {
        disconnectInternal(true);
    }

    @Override
    public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
        String name = method.getName();
        switch (name) {
            case "disconnect":
                disconnectInternal(false);
                return null;
            case "isPrimaryClient":
                return Boolean.TRUE;
            case "getCaptureResultMetadataQueue":
                return CameraFrameworkAccess.newEmptyMqDescriptor();
            case "getCameraInfo":
                ensureOpen();
                return CameraCharacteristicsFactory.build(mConfig);
            case "createDefaultRequest": {
                ensureOpen();
                int templateId = (args != null && args.length >= 1 && args[0] instanceof Integer)
                        ? (Integer) args[0] : CameraFrameworkAccess.TEMPLATE_PREVIEW;
                return CameraRequestTemplates.createDefaultRequest(mConfig, templateId);
            }
            case "beginConfigure":
                beginConfigure();
                return null;
            case "createStream":
                return createStream((OutputConfiguration) args[0]);
            case "deleteStream":
                deleteStream((Integer) args[0]);
                return null;
            case "endConfigure":
                return endConfigure(
                        (Integer) args[0],
                        args.length > 1 ? args[1] : null);
            case "configureStreams":
                return configureStreamsBatched(args[0]);
            case "createInputStream":
                throw CameraFrameworkAccess.serviceSpecific(
                        CameraFrameworkAccess.ERROR_ILLEGAL_ARGUMENT,
                        "Input reprocessing streams are not supported");
            case "getInputSurface":
                throw CameraFrameworkAccess.serviceSpecific(
                        CameraFrameworkAccess.ERROR_INVALID_OPERATION,
                        "No input stream configured");
            case "finalizeOutputConfigurations":
            case "updateOutputConfiguration":
                updateSingleOutputConfig((Integer) args[0], (OutputConfiguration) args[1]);
                return null;
            case "updateOutputConfigurations":
                updateMultiOutputConfigs((int[]) args[0], (OutputConfiguration[]) args[1]);
                return null;
            case "isSessionConfigurationSupported":
                return isSessionConfigSupported((SessionConfiguration) args[0]);
            case "prepare":
            case "prepare2": {
                int sid = (Integer) args[args.length - 1];
                long gen = mDeviceGeneration.get();
                dispatchCallback(gen, () -> CameraFrameworkAccess.invokeOnPrepared(mCallbacks, sid));
                return null;
            }
            case "tearDown":
                return null;
            case "submitRequest": {
                CaptureRequest req = (CaptureRequest) args[0];
                boolean streaming = (Boolean) args[1];
                return submitRequestList(new CaptureRequest[]{req}, streaming);
            }
            case "submitRequestList": {
                CaptureRequest[] reqs = (CaptureRequest[]) args[0];
                boolean streaming = (Boolean) args[1];
                return submitRequestList(reqs, streaming);
            }
            case "cancelRequest":
                return cancelRequest((Integer) args[0]);
            case "flush":
                return flush();
            case "waitUntilIdle":
                waitUntilIdle();
                return null;
            case "setCameraAudioRestriction":
                mAudioRestriction = (Integer) args[0];
                return null;
            case "getGlobalAudioRestriction":
                return mAudioRestriction;
            case "switchToOffline":
                throw CameraFrameworkAccess.serviceSpecific(
                        CameraFrameworkAccess.ERROR_ILLEGAL_ARGUMENT,
                        "Offline camera sessions are not supported");
            default:
                return HostServiceRegistry.UNHANDLED;
        }
    }

    private void ensureOpen() {
        if (mClosed) {
            throw CameraFrameworkAccess.serviceSpecific(
                    CameraFrameworkAccess.ERROR_DISCONNECTED,
                    "Camera device " + mConfig.id + " is closed");
        }
    }

    // ---- Stream Configuration (Legacy + Android 17 Batched Incremental) ----

    private void beginConfigure() {
        synchronized (mLock) {
            ensureOpen();
            mStagingStreams = new LinkedHashMap<>(mActiveStreams);
        }
    }

    private int createStream(OutputConfiguration cfg) {
        synchronized (mLock) {
            ensureOpen();
            if (mStagingStreams == null) {
                mStagingStreams = new LinkedHashMap<>(mActiveStreams);
            }
            StreamEntry entry = buildStreamEntry(mNextStreamId++, cfg);
            mStagingStreams.put(entry.streamId, entry);
            return entry.streamId;
        }
    }

    private void deleteStream(int streamId) {
        synchronized (mLock) {
            ensureOpen();
            if (mStagingStreams == null) {
                mStagingStreams = new LinkedHashMap<>(mActiveStreams);
            }
            mStagingStreams.remove(streamId);
        }
    }

    private int[] endConfigure(int operatingMode, Object /*sessionParams*/ ignored) {
        synchronized (mLock) {
            ensureOpen();
            if (operatingMode != 0) { // NORMAL_MODE = 0
                mStagingStreams = null;
                throw CameraFrameworkAccess.serviceSpecific(
                        CameraFrameworkAccess.ERROR_ILLEGAL_ARGUMENT,
                        "Unsupported session operating mode: " + operatingMode);
            }
            Map<Integer, StreamEntry> candidate = mStagingStreams != null
                    ? mStagingStreams : new LinkedHashMap<>(mActiveStreams);
            validateStreamTableLocked(candidate);
            mActiveStreams.clear();
            mActiveStreams.putAll(candidate);
            mStagingStreams = null;
            return new int[0];  // offlineStreamIds
        }
    }

    private Object configureStreamsBatched(Object sessionAndIds) {
        synchronized (mLock) {
            ensureOpen();
            SessionConfiguration delta = (SessionConfiguration) CameraFrameworkAccess.getSessionDelta(sessionAndIds);
            if (delta != null) {
                if (delta.getSessionType() != SessionConfiguration.SESSION_REGULAR) {
                    throw CameraFrameworkAccess.serviceSpecific(
                            CameraFrameworkAccess.ERROR_ILLEGAL_ARGUMENT,
                            "Unsupported session type: " + delta.getSessionType());
                }
                if (delta.getInputConfiguration() != null) {
                    throw CameraFrameworkAccess.serviceSpecific(
                            CameraFrameworkAccess.ERROR_ILLEGAL_ARGUMENT,
                            "Input reprocessing configurations are not supported");
                }
            }
            int[] deleted = CameraFrameworkAccess.getDeletedStreamIds(sessionAndIds);
            Map<Integer, StreamEntry> candidate = new LinkedHashMap<>(mActiveStreams);
            for (int delId : deleted) {
                candidate.remove(delId);
            }

            List<OutputConfiguration> addedOutputs = delta != null
                    ? delta.getOutputConfigurations() : java.util.Collections.emptyList();
            int[] newIds = new int[addedOutputs.size()];
            for (int i = 0; i < addedOutputs.size(); i++) {
                int sid = mNextStreamId++;
                StreamEntry entry = buildStreamEntry(sid, addedOutputs.get(i));
                candidate.put(sid, entry);
                newIds[i] = sid;
            }

            validateStreamTableLocked(candidate);
            mActiveStreams.clear();
            mActiveStreams.putAll(candidate);
            mStagingStreams = null;
            return CameraFrameworkAccess.newOutputAndInputStreamIds(newIds);
        }
    }

    private void updateSingleOutputConfig(int streamId, OutputConfiguration cfg) {
        updateMultiOutputConfigs(new int[]{streamId}, new OutputConfiguration[]{cfg});
    }

    private void updateMultiOutputConfigs(int[] streamIds, OutputConfiguration[] cfgs) {
        if (streamIds == null || cfgs == null || streamIds.length != cfgs.length) {
            throw CameraFrameworkAccess.serviceSpecific(
                    CameraFrameworkAccess.ERROR_ILLEGAL_ARGUMENT,
                    "Mismatched updateOutputConfigurations arrays");
        }
        synchronized (mLock) {
            ensureOpen();
            Map<Integer, StreamEntry> candidate = new LinkedHashMap<>(mActiveStreams);
            for (int i = 0; i < streamIds.length; i++) {
                int sid = streamIds[i];
                if (!candidate.containsKey(sid)) {
                    throw CameraFrameworkAccess.serviceSpecific(
                            CameraFrameworkAccess.ERROR_ILLEGAL_ARGUMENT,
                            "Unknown stream ID: " + sid);
                }
                candidate.put(sid, buildStreamEntry(sid, cfgs[i]));
            }
            validateStreamTableLocked(candidate);
            mActiveStreams.clear();
            mActiveStreams.putAll(candidate);
        }
    }

    public boolean isSessionConfigSupported(SessionConfiguration cfg) {
        if (cfg == null) return false;
        if (cfg.getSessionType() != SessionConfiguration.SESSION_REGULAR) return false;
        if (cfg.getInputConfiguration() != null) return false;
        List<OutputConfiguration> outputs = cfg.getOutputConfigurations();
        if (outputs == null || outputs.isEmpty()) return false;
        return validateOutputConfigs(outputs, mConfig);
    }

    private static boolean isSupportedBlobDataspace(int dataspace) {
        return dataspace == 0 || dataspace == CameraFrameworkAccess.HAL_DATASPACE_JFIF;
    }

    /**
     * Single unified stream validator shared by isSessionConfigSupported, endConfigure,
     * configureStreams, and updateOutputConfiguration(s). Returns null if valid, or a
     * diagnostic error message if unsupported.
     */
    private static String validateStreamSpec(int w,
                                             int h,
                                             int halFormat,
                                             int dataspace,
                                             VirtualDeviceConfig.CameraEntry cfg) {
        if (w <= 0 || h <= 0 || w > cfg.width || h > cfg.height) {
            return "Stream dimensions " + w + "x" + h + " exceed camera max "
                    + cfg.width + "x" + cfg.height;
        }
        if (halFormat == CameraFrameworkAccess.HAL_FORMAT_BLOB) {
            if (!isSupportedBlobDataspace(dataspace)) {
                return "Unsupported BLOB dataspace 0x" + Integer.toHexString(dataspace);
            }
            return null;
        }
        if (halFormat == CameraFrameworkAccess.HAL_FORMAT_YUV_420_888) {
            if ((w & 1) != 0 || (h & 1) != 0) {
                return "YUV_420_888 dimensions must be even: " + w + "x" + h;
            }
            return null;
        }
        if (halFormat == CameraFrameworkAccess.HAL_FORMAT_PRIVATE
                || halFormat == CameraFrameworkAccess.HAL_FORMAT_RGBA_8888) {
            return null;
        }
        return "Unsupported stream HAL format: 0x" + Integer.toHexString(halFormat);
    }

    public static boolean validateOutputConfigs(List<OutputConfiguration> outputs,
                                                VirtualDeviceConfig.CameraEntry cfg) {
        if (outputs == null || outputs.isEmpty() || cfg == null) return false;
        int procCount = 0;
        int stallCount = 0;
        for (OutputConfiguration oc : outputs) {
            if (oc == null) return false;
            List<Surface> surfs = oc.getSurfaces();
            if (surfs != null && !surfs.isEmpty()) {
                int[] info = new int[5];
                long sid = nativeResolveCameraSurface(surfs.get(0), info);
                if (sid == 0) return false;
                String err = validateStreamSpec(info[0], info[1], info[2], info[3], cfg);
                if (err != null) return false;
                if (info[2] == CameraFrameworkAccess.HAL_FORMAT_BLOB) {
                    stallCount++;
                } else {
                    procCount++;
                }
            } else {
                // Deferred output configuration without an attached Surface yet.
                procCount++;
            }
        }
        return procCount <= 3 && stallCount <= 1;
    }

    private StreamEntry buildStreamEntry(int streamId, OutputConfiguration cfg) {
        if (cfg == null) {
            throw CameraFrameworkAccess.serviceSpecific(
                    CameraFrameworkAccess.ERROR_ILLEGAL_ARGUMENT, "Null OutputConfiguration");
        }
        List<Surface> surfaces = new ArrayList<>();
        List<Long> surfaceIds = new ArrayList<>();
        int w = mConfig.width;
        int h = mConfig.height;
        int halFormat = CameraFrameworkAccess.HAL_FORMAT_PRIVATE;
        int dataspace = 0;
        boolean isReader = false;

        List<Surface> rawSurfaces = cfg.getSurfaces();
        if (rawSurfaces != null) {
            for (Surface s : rawSurfaces) {
                if (s == null) continue;
                int[] info = new int[5];
                long sid = nativeResolveCameraSurface(s, info);
                if (sid == 0) {
                    throw CameraFrameworkAccess.serviceSpecific(
                            CameraFrameworkAccess.ERROR_ILLEGAL_ARGUMENT,
                            "OutputConfiguration contains an invalid or abandoned Surface");
                }
                if (surfaces.isEmpty()) {
                    w = info[0];
                    h = info[1];
                    halFormat = info[2];
                    dataspace = info[3];
                    isReader = info[4] != 0;
                }
                surfaces.add(s);
                surfaceIds.add(sid);
            }
        }
        return new StreamEntry(streamId, surfaces, surfaceIds, w, h, halFormat, dataspace, isReader);
    }

    private void validateStreamTableLocked(Map<Integer, StreamEntry> table) {
        int procCount = 0;
        int stallCount = 0;
        for (StreamEntry e : table.values()) {
            String err = validateStreamSpec(e.width, e.height, e.halFormat, e.dataspace, mConfig);
            if (err != null) {
                throw CameraFrameworkAccess.serviceSpecific(
                        CameraFrameworkAccess.ERROR_ILLEGAL_ARGUMENT, err);
            }
            if (e.halFormat == CameraFrameworkAccess.HAL_FORMAT_BLOB) {
                stallCount++;
            } else {
                procCount++;
            }
        }
        if (procCount > 3 || stallCount > 1) {
            throw CameraFrameworkAccess.serviceSpecific(
                    CameraFrameworkAccess.ERROR_ILLEGAL_ARGUMENT,
                    "Stream combination exceeds LIMITED output limits (proc=" + procCount
                            + ", stalling=" + stallCount + ")");
        }
    }

    // ---- Request Submission, Cancellation, Flush, Idle ----

    private Object submitRequestList(CaptureRequest[] requests, boolean streaming) {
        if (requests == null || requests.length == 0) {
            throw CameraFrameworkAccess.serviceSpecific(
                    CameraFrameworkAccess.ERROR_ILLEGAL_ARGUMENT, "Empty request list");
        }
        synchronized (mLock) {
            ensureOpen();
            if (mActiveStreams.isEmpty()) {
                throw CameraFrameworkAccess.serviceSpecific(
                        CameraFrameworkAccess.ERROR_ILLEGAL_ARGUMENT,
                        "No output streams configured");
            }

            // Snapshot targets and metadata synchronously BEFORE CameraDeviceImpl clears mStreamIdxArray.
            List<RequestSnapshot> snapshots = new ArrayList<>(requests.length);
            for (CaptureRequest req : requests) {
                if (req == null) {
                    throw CameraFrameworkAccess.serviceSpecific(
                            CameraFrameworkAccess.ERROR_ILLEGAL_ARGUMENT, "Null CaptureRequest");
                }
                Collection<Surface> reqTargets = CameraFrameworkAccess.getCaptureRequestTargets(req);
                if (reqTargets == null || reqTargets.isEmpty()) {
                    throw CameraFrameworkAccess.serviceSpecific(
                            CameraFrameworkAccess.ERROR_ILLEGAL_ARGUMENT,
                            "CaptureRequest has no target surfaces");
                }
                List<TargetSnapshot> resolvedTargets = new ArrayList<>(reqTargets.size());
                Set<Long> seenSids = new HashSet<>();
                for (Surface s : reqTargets) {
                    int[] info = new int[5];
                    long sid = nativeResolveCameraSurface(s, info);
                    if (sid == 0) {
                        throw CameraFrameworkAccess.serviceSpecific(
                                CameraFrameworkAccess.ERROR_ILLEGAL_ARGUMENT,
                                "CaptureRequest targets an abandoned Surface");
                    }
                    StreamEntry stream = findStreamForSurfaceIdLocked(sid);
                    if (stream == null) {
                        throw CameraFrameworkAccess.serviceSpecific(
                                CameraFrameworkAccess.ERROR_ILLEGAL_ARGUMENT,
                                "CaptureRequest targets an unconfigured Surface");
                    }
                    if (seenSids.add(sid)) {
                        int tw = info[0] > 0 ? info[0] : stream.width;
                        int th = info[1] > 0 ? info[1] : stream.height;
                        resolvedTargets.add(new TargetSnapshot(stream.streamId, s, tw, th, stream.halFormat));
                    }
                }
                Object metaCopy = CameraFrameworkAccess.copyCaptureRequestMetadata(req);
                snapshots.add(new RequestSnapshot(resolvedTargets, metaCopy, mConfig));
            }

            int requestId = mNextRequestId++;
            long lastFrameNumber;
            if (streaming) {
                long prevLast = (mRepeating != null) ? mRepeating.lastAssignedFrameNumber : -1L;
                mRepeating = new RepeatingSequence(requestId, snapshots);
                lastFrameNumber = prevLast;
            } else {
                long firstFrame = mNextFrameNumber;
                for (int i = 0; i < snapshots.size(); i++) {
                    long fn = mNextFrameNumber++;
                    mSingleQueue.addLast(new QueuedCapture(requestId, i, fn, snapshots.get(i), false));
                }
                lastFrameNumber = firstFrame + snapshots.size() - 1L;
            }
            mWasIdle = false;
            mLock.notifyAll();
            return CameraFrameworkAccess.newSubmitInfo(requestId, lastFrameNumber);
        }
    }

    private StreamEntry findStreamForSurfaceIdLocked(long sid) {
        for (StreamEntry e : mActiveStreams.values()) {
            for (long esid : e.surfaceIds) {
                if (esid == sid) return e;
            }
        }
        return null;
    }

    private long cancelRequest(int requestId) {
        synchronized (mLock) {
            if (mClosed) return -1L;
            if (mRepeating != null && mRepeating.requestId == requestId) {
                long last = mRepeating.lastAssignedFrameNumber;
                mRepeating = null;
                mLock.notifyAll();
                return last;
            }
            return -1L;
        }
    }

    private long flush() {
        List<QueuedCapture> dropped = new ArrayList<>();
        long lastRepeating;
        long gen;
        synchronized (mLock) {
            if (mClosed) return -1L;
            lastRepeating = (mRepeating != null) ? mRepeating.lastAssignedFrameNumber : -1L;
            mRepeating = null;
            while (!mSingleQueue.isEmpty()) {
                dropped.add(mSingleQueue.pollFirst());
            }
            gen = mDeviceGeneration.get();
            mLock.notifyAll();
        }
        // Account for every dropped numbered single capture with ERROR_CAMERA_REQUEST.
        for (QueuedCapture q : dropped) {
            Object extras = CameraFrameworkAccess.newCaptureResultExtras(
                    q.requestId, q.subsequenceId, 0, 0, q.frameNumber, 0, -1,
                    mLastCompletedFrameNumber);
            dispatchCallback(gen, () -> CameraFrameworkAccess.invokeOnDeviceError(
                    mCallbacks, CameraFrameworkAccess.ERROR_CAMERA_REQUEST, extras));
        }
        // Wait for any in-flight frame processing to finish (does NOT wait on callback thread).
        waitUntilProcessingIdleLocked();
        return lastRepeating;
    }

    private void waitUntilIdle() {
        synchronized (mLock) {
            if (mClosed) return;
            if (mRepeating != null) {
                throw CameraFrameworkAccess.serviceSpecific(
                        CameraFrameworkAccess.ERROR_INVALID_OPERATION,
                        "Cannot waitUntilIdle while repeating request is active");
            }
        }
        waitUntilProcessingIdleLocked();
    }

    private void waitUntilProcessingIdleLocked() {
        if (Thread.currentThread() == mCaptureWorker) return;
        long deadlineMs = SystemClock.uptimeMillis() + 5000L;
        boolean timedOut = false;
        synchronized (mLock) {
            while (!mClosed && (mInFlight || !mSingleQueue.isEmpty())) {
                long rem = deadlineMs - SystemClock.uptimeMillis();
                if (rem <= 0) {
                    timedOut = true;
                    break;
                }
                try {
                    mLock.wait(Math.min(rem, 50L));
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    timedOut = true;
                    break;
                }
            }
        }
        if (timedOut) {
            throw CameraFrameworkAccess.serviceSpecific(
                    CameraFrameworkAccess.ERROR_TIMED_OUT,
                    "Timed out waiting for camera " + mConfig.id + " to become idle");
        }
    }

    private void disconnectInternal(boolean notifyDisconnected) {
        boolean firstClose;
        boolean sendDisconnect;
        long lastCompleted;
        synchronized (mLock) {
            firstClose = !mClosed;
            sendDisconnect = notifyDisconnected && !mDisconnectNotified && mCallbacks != null;
            mClosed = true;
            if (sendDisconnect) {
                mDisconnectNotified = true;
            }
            mDeviceGeneration.incrementAndGet();
            mRepeating = null;
            mSingleQueue.clear();
            mActiveStreams.clear();
            mStagingStreams = null;
            lastCompleted = mLastCompletedFrameNumber;
            mLock.notifyAll();
        }
        if (firstClose) {
            mCaptureWorker.interrupt();
            if (Thread.currentThread() != mCaptureWorker) {
                try {
                    mCaptureWorker.join(1000L);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                }
            }
            if (sendDisconnect) {
                // Terminal disconnect event bypasses generation/closed checks and uses
                // graceful shutdown() so CameraDeviceImpl receives ERROR_CAMERA_DISCONNECTED.
                final Object extras = CameraFrameworkAccess.newCaptureResultExtras(
                        -1, 0, 0, 0, -1L, 0, -1, lastCompleted);
                try {
                    mCallbackDispatcher.execute(() -> CameraFrameworkAccess.invokeOnDeviceError(
                            mCallbacks, CameraFrameworkAccess.ERROR_CAMERA_DISCONNECTED, extras));
                } catch (Throwable ignored) {}
                mCallbackDispatcher.shutdown();
            } else {
                mCallbackDispatcher.shutdownNow();
            }
            if (mCloseObserver != null) {
                mCloseObserver.onDeviceClosed(mConfig.id, this);
            }
        }
    }

    // ---- Capture Worker Loop ----

    private void captureLoop() {
        final long frameIntervalNs = 1_000_000_000L / Math.max(1, mConfig.fps);
        long nextRepeatingDeadlineNs = 0L;

        while (!mClosed) {
            QueuedCapture job = null;
            boolean notifyQueueEmpty = false;
            boolean notifyIdle = false;
            long gen;

            synchronized (mLock) {
                while (!mClosed) {
                    if (!mSingleQueue.isEmpty()) {
                        job = mSingleQueue.pollFirst();
                        notifyQueueEmpty = mSingleQueue.isEmpty();
                        mInFlight = true;
                        mWasIdle = false;
                        break;
                    }
                    if (mRepeating != null && !mRepeating.requests.isEmpty()) {
                        long nowNs = System.nanoTime();
                        if (nextRepeatingDeadlineNs == 0L) {
                            nextRepeatingDeadlineNs = nowNs;
                        }
                        long waitNs = nextRepeatingDeadlineNs - nowNs;
                        if (waitNs > 1_000_000L) {
                            long ms = waitNs / 1_000_000L;
                            int ns = (int) (waitNs % 1_000_000L);
                            try {
                                mLock.wait(ms, ns);
                            } catch (InterruptedException ignored) {}
                            continue;
                        }
                        // Advance deadline without accumulating missed ticks.
                        nextRepeatingDeadlineNs += frameIntervalNs;
                        if (nextRepeatingDeadlineNs < nowNs) {
                            nextRepeatingDeadlineNs = nowNs + frameIntervalNs;
                        }
                        // Schedule the first request of the repeating sequence (and queue any burst tail).
                        RepeatingSequence rep = mRepeating;
                        long firstFn = mNextFrameNumber;
                        for (int i = 0; i < rep.requests.size(); i++) {
                            long fn = mNextFrameNumber++;
                            rep.lastAssignedFrameNumber = fn;
                            QueuedCapture qc = new QueuedCapture(rep.requestId, i, fn, rep.requests.get(i), true);
                            if (i == 0) {
                                job = qc;
                            } else {
                                mSingleQueue.addLast(qc);
                            }
                        }
                        mInFlight = true;
                        mWasIdle = false;
                        break;
                    }
                    nextRepeatingDeadlineNs = 0L;
                    if (!mWasIdle) {
                        mWasIdle = true;
                        notifyIdle = true;
                        break;
                    }
                    try {
                        mLock.wait(250L);
                    } catch (InterruptedException ignored) {}
                }
                gen = mDeviceGeneration.get();
            }

            if (mClosed) break;

            if (notifyIdle) {
                dispatchCallback(gen, () -> CameraFrameworkAccess.invokeOnDeviceIdle(mCallbacks));
                continue;
            }
            if (job == null) continue;

            if (notifyQueueEmpty) {
                dispatchCallback(gen, () -> CameraFrameworkAccess.invokeOnRequestQueueEmpty(mCallbacks));
            }

            try {
                processCaptureJob(job, gen, frameIntervalNs);
            } catch (Throwable t) {
                System.err.println("[Artlet][Camera] Capture job failed on camera "
                        + mConfig.id + ": " + t);
                if (!mClosed) {
                    final Object errExtras = CameraFrameworkAccess.newCaptureResultExtras(
                            job.requestId, job.subsequenceId, 0, 0, job.frameNumber,
                            0, -1, mLastCompletedFrameNumber);
                    dispatchCallback(gen, () -> CameraFrameworkAccess.invokeOnDeviceError(
                            mCallbacks, CameraFrameworkAccess.ERROR_CAMERA_REQUEST, errExtras));
                }
            } finally {
                synchronized (mLock) {
                    mLastCompletedFrameNumber = job.frameNumber;
                    mInFlight = false;
                    mLock.notifyAll();
                }
            }
        }
    }

    private void processCaptureJob(QueuedCapture job, long gen, long frameIntervalNs) {
        // Central invariant: ONE timestamp T across onCaptureStarted, SENSOR_TIMESTAMP,
        // ImageReader Image.getTimestamp(), and SurfaceTexture.getTimestamp().
        final long timestampNs = SystemClock.elapsedRealtimeNanos();
        final long prevCompleted = mLastCompletedFrameNumber;
        final RequestSnapshot req = job.request;

        final Object startExtras = CameraFrameworkAccess.newCaptureResultExtras(
                job.requestId, job.subsequenceId, 0, 0, job.frameNumber,
                0, -1, prevCompleted);
        dispatchCallback(gen, () -> CameraFrameworkAccess.invokeOnCaptureStarted(
                mCallbacks, startExtras, timestampNs));

        // Advance deterministic 3A state machine.
        Camera3AState.StepResult aaa = m3A.advance(
                req.afMode, req.afTrigger, req.aePrecaptureTrigger, req.aeLock, req.awbLock);

        // Deliver frame to each requested output surface.
        Rect crop = req.cropRegion;
        for (TargetSnapshot target : req.targets) {
            if (mClosed) return;
            int rc = nativeDeliverCameraFrame(
                    mConfig.numericId,
                    target.surface,
                    target.width,
                    target.height,
                    crop.left,
                    crop.top,
                    crop.right,
                    crop.bottom,
                    mConfig.width,
                    mConfig.height,
                    timestampNs);
            boolean ok;
            if (rc == 1) {
                // Target is JPEG/BLOB ImageReader: encode JPEG on demand only for this request.
                ok = deliverJpegTarget(target, req, timestampNs);
            } else {
                ok = (rc == 0);
            }
            if (!ok && !mClosed) {
                final int errStreamId = target.streamId;
                final Object bufErrExtras = CameraFrameworkAccess.newCaptureResultExtras(
                        job.requestId, job.subsequenceId, 0, 0, job.frameNumber,
                        0, errStreamId, prevCompleted);
                dispatchCallback(gen, () -> CameraFrameworkAccess.invokeOnDeviceError(
                        mCallbacks, CameraFrameworkAccess.ERROR_CAMERA_BUFFER, bufErrExtras));
            }
        }

        if (mClosed) return;

        // Build and deliver final CaptureResult metadata.
        Object resultMeta = buildResultMetadata(req, aaa, timestampNs, frameIntervalNs);
        final Object resExtras = CameraFrameworkAccess.newCaptureResultExtras(
                job.requestId, job.subsequenceId, 0, 0, job.frameNumber,
                1, -1, prevCompleted);
        dispatchCallback(gen, () -> CameraFrameworkAccess.invokeOnResultReceived(
                mCallbacks, resultMeta, resExtras));
    }

    private boolean deliverJpegTarget(TargetSnapshot target, RequestSnapshot req, long timestampNs) {
        try {
            Rect crop = req.cropRegion;
            byte[] rgba = nativeCopyCameraCroppedRgba(
                    mConfig.numericId,
                    target.width,
                    target.height,
                    crop.left,
                    crop.top,
                    crop.right,
                    crop.bottom,
                    mConfig.width,
                    mConfig.height);
            if (rgba == null || rgba.length < target.width * target.height * 4) {
                return false;
            }
            Bitmap bmp = Bitmap.createBitmap(target.width, target.height, Bitmap.Config.ARGB_8888);
            bmp.copyPixelsFromBuffer(ByteBuffer.wrap(rgba));

            Bitmap toCompress = bmp;
            int ori = ((req.jpegOrientation % 360) + 360) % 360;
            if (ori == 90 || ori == 180 || ori == 270) {
                Matrix m = new Matrix();
                m.postRotate(ori);
                toCompress = Bitmap.createBitmap(bmp, 0, 0, bmp.getWidth(), bmp.getHeight(), m, true);
                if (toCompress != bmp) {
                    bmp.recycle();
                }
            }
            ByteArrayOutputStream baos = new ByteArrayOutputStream(65536);
            int quality = Math.max(1, Math.min(100, req.jpegQuality & 0xFF));
            boolean compressed = toCompress.compress(Bitmap.CompressFormat.JPEG, quality, baos);
            int outW = toCompress.getWidth();
            int outH = toCompress.getHeight();
            toCompress.recycle();
            if (!compressed || baos.size() == 0) {
                return false;
            }
            return nativeDeliverCameraJpeg(
                    target.surface, baos.toByteArray(), outW, outH, timestampNs);
        } catch (Throwable t) {
            System.err.println("[Artlet][Camera] JPEG encode failed: " + t);
            return false;
        }
    }

    private Object buildResultMetadata(RequestSnapshot req,
                                       Camera3AState.StepResult aaa,
                                       long timestampNs,
                                       long frameIntervalNs) {
        Object meta = CameraFrameworkAccess.newMetadataNative();
        CameraFrameworkAccess.setCameraId(meta, mConfig.numericId);

        CameraFrameworkAccess.set(meta, CaptureResult.CONTROL_MODE, req.controlMode);
        CameraFrameworkAccess.set(meta, CaptureResult.CONTROL_CAPTURE_INTENT, req.captureIntent);
        CameraFrameworkAccess.set(meta, CaptureResult.CONTROL_AE_MODE, req.aeMode);
        CameraFrameworkAccess.set(meta, CaptureResult.CONTROL_AE_ANTIBANDING_MODE, req.aeAntibanding);
        CameraFrameworkAccess.set(meta, CaptureResult.CONTROL_AE_EXPOSURE_COMPENSATION, req.aeComp);
        CameraFrameworkAccess.set(meta, CaptureResult.CONTROL_AE_LOCK, req.aeLock);
        CameraFrameworkAccess.set(meta, CaptureResult.CONTROL_AE_PRECAPTURE_TRIGGER, req.aePrecaptureTrigger);
        CameraFrameworkAccess.set(meta, CaptureResult.CONTROL_AE_STATE, aaa.aeState);
        CameraFrameworkAccess.set(meta, CaptureResult.CONTROL_AE_TARGET_FPS_RANGE, req.aeFpsRange);
        CameraFrameworkAccess.set(meta, CaptureResult.CONTROL_AF_MODE, req.afMode);
        CameraFrameworkAccess.set(meta, CaptureResult.CONTROL_AF_TRIGGER, req.afTrigger);
        CameraFrameworkAccess.set(meta, CaptureResult.CONTROL_AF_STATE, aaa.afState);
        CameraFrameworkAccess.set(meta, CaptureResult.CONTROL_AWB_MODE, req.awbMode);
        CameraFrameworkAccess.set(meta, CaptureResult.CONTROL_AWB_LOCK, req.awbLock);
        CameraFrameworkAccess.set(meta, CaptureResult.CONTROL_AWB_STATE, aaa.awbState);
        CameraFrameworkAccess.set(meta, CaptureResult.CONTROL_EFFECT_MODE, req.effectMode);
        CameraFrameworkAccess.set(meta, CaptureResult.CONTROL_SCENE_MODE, req.sceneMode);
        CameraFrameworkAccess.set(meta, CaptureResult.CONTROL_VIDEO_STABILIZATION_MODE, req.videoStabMode);
        CameraFrameworkAccess.set(meta, CaptureResult.CONTROL_ENABLE_ZSL, req.enableZsl);
        CameraFrameworkAccess.set(meta, CaptureResult.CONTROL_ZOOM_RATIO, req.zoomRatio);
        CameraFrameworkAccess.set(meta, CaptureResult.SCALER_CROP_REGION, req.cropRegion);

        CameraFrameworkAccess.set(meta, CaptureResult.FLASH_MODE, req.flashMode);
        CameraFrameworkAccess.set(meta, CaptureResult.FLASH_STATE, CameraMetadata.FLASH_STATE_UNAVAILABLE);
        CameraFrameworkAccess.set(meta, CaptureResult.LENS_APERTURE, 2.0f);
        CameraFrameworkAccess.set(meta, CaptureResult.LENS_FILTER_DENSITY, 0.0f);
        CameraFrameworkAccess.set(meta, CaptureResult.LENS_FOCAL_LENGTH, 4.0f);
        CameraFrameworkAccess.set(meta, CaptureResult.LENS_FOCUS_DISTANCE, mConfig.front ? 0.0f : 0.2f);
        CameraFrameworkAccess.set(meta, CaptureResult.LENS_OPTICAL_STABILIZATION_MODE,
                CameraMetadata.LENS_OPTICAL_STABILIZATION_MODE_OFF);
        CameraFrameworkAccess.set(meta, CaptureResult.LENS_STATE, CameraMetadata.LENS_STATE_STATIONARY);

        CameraFrameworkAccess.set(meta, CaptureResult.SENSOR_TIMESTAMP, timestampNs);
        CameraFrameworkAccess.set(meta, CaptureResult.SENSOR_FRAME_DURATION, frameIntervalNs);
        CameraFrameworkAccess.set(meta, CaptureResult.SENSOR_EXPOSURE_TIME, 10_000_000L);
        CameraFrameworkAccess.set(meta, CaptureResult.SENSOR_SENSITIVITY, 200);
        CameraFrameworkAccess.set(meta, CaptureResult.SENSOR_TEST_PATTERN_MODE,
                CameraMetadata.SENSOR_TEST_PATTERN_MODE_OFF);

        CameraFrameworkAccess.set(meta, CaptureResult.COLOR_CORRECTION_ABERRATION_MODE,
                CameraMetadata.COLOR_CORRECTION_ABERRATION_MODE_OFF);
        CameraFrameworkAccess.set(meta, CaptureResult.EDGE_MODE, CameraMetadata.EDGE_MODE_OFF);
        CameraFrameworkAccess.set(meta, CaptureResult.HOT_PIXEL_MODE, CameraMetadata.HOT_PIXEL_MODE_OFF);
        CameraFrameworkAccess.set(meta, CaptureResult.NOISE_REDUCTION_MODE,
                CameraMetadata.NOISE_REDUCTION_MODE_OFF);
        CameraFrameworkAccess.set(meta, CaptureResult.SHADING_MODE, CameraMetadata.SHADING_MODE_OFF);
        CameraFrameworkAccess.set(meta, CaptureResult.TONEMAP_MODE, CameraMetadata.TONEMAP_MODE_FAST);
        CameraFrameworkAccess.set(meta, CaptureResult.STATISTICS_FACE_DETECT_MODE,
                CameraMetadata.STATISTICS_FACE_DETECT_MODE_OFF);
        CameraFrameworkAccess.set(meta, CaptureResult.STATISTICS_HOT_PIXEL_MAP_MODE, Boolean.FALSE);
        CameraFrameworkAccess.set(meta, CaptureResult.STATISTICS_LENS_SHADING_MAP_MODE,
                CameraMetadata.STATISTICS_LENS_SHADING_MAP_MODE_OFF);
        CameraFrameworkAccess.set(meta, CaptureResult.STATISTICS_SCENE_FLICKER,
                CameraMetadata.STATISTICS_SCENE_FLICKER_NONE);
        CameraFrameworkAccess.set(meta, CaptureResult.REQUEST_PIPELINE_DEPTH, (byte) 2);

        CameraFrameworkAccess.set(meta, CaptureResult.JPEG_QUALITY, req.jpegQuality);
        CameraFrameworkAccess.set(meta, CaptureResult.JPEG_ORIENTATION, req.jpegOrientation);
        CameraFrameworkAccess.set(meta, CaptureResult.JPEG_THUMBNAIL_QUALITY, req.jpegThumbQuality);
        CameraFrameworkAccess.set(meta, CaptureResult.JPEG_THUMBNAIL_SIZE, req.jpegThumbSize);
        return meta;
    }

    private void dispatchCallback(long expectedGen, Runnable task) {
        if (mClosed || mDeviceGeneration.get() != expectedGen) return;
        try {
            mCallbackDispatcher.execute(() -> {
                if (mClosed || mDeviceGeneration.get() != expectedGen) return;
                task.run();
            });
        } catch (Throwable ignored) {
            // Executor already shut down during disconnect.
        }
    }
}
