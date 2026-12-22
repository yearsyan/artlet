package dev.artlet.services.camera;

import android.graphics.Rect;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraMetadata;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.CaptureResult;
import android.util.Range;
import android.util.Rational;
import android.util.Size;
import android.util.SizeF;

import dev.artlet.services.VirtualDeviceConfig;

import java.util.ArrayList;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Set;

/**
 * Builds spec-coherent LIMITED-level CameraCharacteristics metadata (CameraMetadataNative)
 * for a virtual camera entry, satisfying both Camera2 and Jetpack CameraX validation.
 */
public final class CameraCharacteristicsFactory {
    public static final float MAX_DIGITAL_ZOOM = 4.0f;

    private static final int[][] CANDIDATE_SIZES = {
            {1920, 1080},
            {1280, 960},
            {1280, 720},
            {1024, 768},
            {800, 600},
            {640, 480},
            {640, 360},
            {320, 240},
    };

    private static final int[] OUTPUT_HAL_FORMATS = {
            CameraFrameworkAccess.HAL_FORMAT_PRIVATE,
            CameraFrameworkAccess.HAL_FORMAT_YUV_420_888,
            CameraFrameworkAccess.HAL_FORMAT_BLOB,
            CameraFrameworkAccess.HAL_FORMAT_RGBA_8888,
    };

    private CameraCharacteristicsFactory() {}

    public static List<Size> supportedSizesFor(VirtualDeviceConfig.CameraEntry cfg) {
        int maxW = cfg.width;
        int maxH = cfg.height;
        List<Size> sizes = new ArrayList<>();
        Set<String> seen = new LinkedHashSet<>();

        // Always include the configured maximum sensor resolution first.
        sizes.add(new Size(maxW, maxH));
        seen.add(maxW + "x" + maxH);

        for (int[] wh : CANDIDATE_SIZES) {
            int w = wh[0];
            int h = wh[1];
            if (w <= maxW && h <= maxH) {
                String k = w + "x" + h;
                if (seen.add(k)) {
                    sizes.add(new Size(w, h));
                }
            }
        }
        // Sort descending by area, then width.
        sizes.sort((a, b) -> {
            long areaCmp = Long.compare((long) b.getWidth() * b.getHeight(),
                    (long) a.getWidth() * a.getHeight());
            return areaCmp != 0 ? (int) areaCmp : Integer.compare(b.getWidth(), a.getWidth());
        });
        return sizes;
    }

    public static Object build(VirtualDeviceConfig.CameraEntry cfg) {
        Object meta = CameraFrameworkAccess.newMetadataNative();
        CameraFrameworkAccess.setCameraId(meta, cfg.numericId);

        int w = cfg.width;
        int h = cfg.height;
        int fps = cfg.fps > 0 ? cfg.fps : 30;
        long minFrameDurNs = 1_000_000_000L / fps;
        List<Integer> charKeys = new ArrayList<>();

        // Identity, hardware level, capabilities (must precede StreamConfigurationMap queries)
        setChar(meta, charKeys, CameraCharacteristics.INFO_SUPPORTED_HARDWARE_LEVEL,
                CameraMetadata.INFO_SUPPORTED_HARDWARE_LEVEL_LIMITED);
        setChar(meta, charKeys, CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES,
                new int[]{CameraMetadata.REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE});
        setChar(meta, charKeys, CameraCharacteristics.LENS_FACING,
                cfg.front ? CameraMetadata.LENS_FACING_FRONT : CameraMetadata.LENS_FACING_BACK);
        setChar(meta, charKeys, CameraCharacteristics.SENSOR_ORIENTATION, cfg.orientation);

        // Sensor geometry & timing
        Rect activeArray = new Rect(0, 0, w, h);
        setChar(meta, charKeys, CameraCharacteristics.SENSOR_INFO_ACTIVE_ARRAY_SIZE, activeArray);
        setChar(meta, charKeys, CameraCharacteristics.SENSOR_INFO_PRE_CORRECTION_ACTIVE_ARRAY_SIZE, activeArray);
        setChar(meta, charKeys, CameraCharacteristics.SENSOR_INFO_PIXEL_ARRAY_SIZE, new Size(w, h));
        setChar(meta, charKeys, CameraCharacteristics.SENSOR_INFO_PHYSICAL_SIZE,
                new SizeF(4.8f, 4.8f * ((float) h / (float) w)));
        setChar(meta, charKeys, CameraCharacteristics.SENSOR_INFO_TIMESTAMP_SOURCE,
                CameraMetadata.SENSOR_INFO_TIMESTAMP_SOURCE_REALTIME);
        setChar(meta, charKeys, CameraCharacteristics.SENSOR_AVAILABLE_TEST_PATTERN_MODES,
                new int[]{CameraMetadata.SENSOR_TEST_PATTERN_MODE_OFF});
        setChar(meta, charKeys, CameraCharacteristics.SENSOR_MAX_ANALOG_SENSITIVITY, 800);
        setChar(meta, charKeys, CameraCharacteristics.SENSOR_INFO_SENSITIVITY_RANGE,
                new Range<>(100, 1600));
        setChar(meta, charKeys, CameraCharacteristics.SENSOR_INFO_EXPOSURE_TIME_RANGE,
                new Range<>(100_000L, 100_000_000L));
        setChar(meta, charKeys, CameraCharacteristics.SENSOR_INFO_MAX_FRAME_DURATION, 100_000_000L);

        // Lens & flash
        setChar(meta, charKeys, CameraCharacteristics.LENS_INFO_AVAILABLE_FOCAL_LENGTHS, new float[]{4.0f});
        setChar(meta, charKeys, CameraCharacteristics.LENS_INFO_AVAILABLE_APERTURES, new float[]{2.0f});
        setChar(meta, charKeys, CameraCharacteristics.LENS_INFO_AVAILABLE_FILTER_DENSITIES, new float[]{0.0f});
        setChar(meta, charKeys, CameraCharacteristics.LENS_INFO_MINIMUM_FOCUS_DISTANCE,
                cfg.front ? 0.0f : 10.0f);
        setChar(meta, charKeys, CameraCharacteristics.LENS_INFO_HYPERFOCAL_DISTANCE,
                cfg.front ? 0.0f : 0.2f);
        setChar(meta, charKeys, CameraCharacteristics.LENS_INFO_FOCUS_DISTANCE_CALIBRATION,
                CameraMetadata.LENS_INFO_FOCUS_DISTANCE_CALIBRATION_UNCALIBRATED);
        setChar(meta, charKeys, CameraCharacteristics.LENS_INFO_AVAILABLE_OPTICAL_STABILIZATION,
                new int[]{CameraMetadata.LENS_OPTICAL_STABILIZATION_MODE_OFF});
        // Required by Android 17 CameraDeviceImpl$CameraDeviceCallbacks.onResultReceived()
        CameraFrameworkAccess.writeIntArray(meta, "android.lens.info.shadingMapSize", new int[]{1, 1});
        charKeys.add(CameraFrameworkAccess.getTag("android.lens.info.shadingMapSize"));
        setChar(meta, charKeys, CameraCharacteristics.FLASH_INFO_AVAILABLE, Boolean.FALSE);

        // Controls (3A, FPS, Zoom, Crop, Effects, Scene, Stabilization)
        setChar(meta, charKeys, CameraCharacteristics.CONTROL_AVAILABLE_MODES,
                new int[]{CameraMetadata.CONTROL_MODE_AUTO});
        setChar(meta, charKeys, CameraCharacteristics.CONTROL_AE_AVAILABLE_MODES,
                new int[]{CameraMetadata.CONTROL_AE_MODE_ON});
        @SuppressWarnings("unchecked")
        Range<Integer>[] fpsRanges = fps > 15
                ? new Range[]{new Range<>(15, fps), new Range<>(fps, fps)}
                : new Range[]{new Range<>(fps, fps)};
        setChar(meta, charKeys, CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES, fpsRanges);
        setChar(meta, charKeys, CameraCharacteristics.CONTROL_AE_AVAILABLE_ANTIBANDING_MODES,
                new int[]{
                        CameraMetadata.CONTROL_AE_ANTIBANDING_MODE_OFF,
                        CameraMetadata.CONTROL_AE_ANTIBANDING_MODE_AUTO,
                });
        setChar(meta, charKeys, CameraCharacteristics.CONTROL_AE_COMPENSATION_RANGE, new Range<>(0, 0));
        setChar(meta, charKeys, CameraCharacteristics.CONTROL_AE_COMPENSATION_STEP, new Rational(1, 3));
        setChar(meta, charKeys, CameraCharacteristics.CONTROL_AE_LOCK_AVAILABLE, Boolean.TRUE);

        int[] afModes = cfg.front
                ? new int[]{CameraMetadata.CONTROL_AF_MODE_OFF}
                : new int[]{
                        CameraMetadata.CONTROL_AF_MODE_OFF,
                        CameraMetadata.CONTROL_AF_MODE_AUTO,
                        CameraMetadata.CONTROL_AF_MODE_CONTINUOUS_PICTURE,
                        CameraMetadata.CONTROL_AF_MODE_CONTINUOUS_VIDEO,
                };
        setChar(meta, charKeys, CameraCharacteristics.CONTROL_AF_AVAILABLE_MODES, afModes);
        setChar(meta, charKeys, CameraCharacteristics.CONTROL_AWB_AVAILABLE_MODES,
                new int[]{CameraMetadata.CONTROL_AWB_MODE_AUTO});
        setChar(meta, charKeys, CameraCharacteristics.CONTROL_AWB_LOCK_AVAILABLE, Boolean.TRUE);
        CameraFrameworkAccess.writeIntArray(meta, "android.control.maxRegions", new int[]{0, 0, 0});
        charKeys.add(CameraFrameworkAccess.getTag("android.control.maxRegions"));
        setChar(meta, charKeys, CameraCharacteristics.CONTROL_AVAILABLE_EFFECTS,
                new int[]{CameraMetadata.CONTROL_EFFECT_MODE_OFF});
        setChar(meta, charKeys, CameraCharacteristics.CONTROL_AVAILABLE_SCENE_MODES,
                new int[]{CameraMetadata.CONTROL_SCENE_MODE_DISABLED});
        setChar(meta, charKeys, CameraCharacteristics.CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES,
                new int[]{CameraMetadata.CONTROL_VIDEO_STABILIZATION_MODE_OFF});
        setChar(meta, charKeys, CameraCharacteristics.CONTROL_ZOOM_RATIO_RANGE,
                new Range<>(1.0f, MAX_DIGITAL_ZOOM));

        // Scaler & processing
        setChar(meta, charKeys, CameraCharacteristics.SCALER_AVAILABLE_MAX_DIGITAL_ZOOM, MAX_DIGITAL_ZOOM);
        setChar(meta, charKeys, CameraCharacteristics.SCALER_CROPPING_TYPE,
                CameraMetadata.SCALER_CROPPING_TYPE_CENTER_ONLY);
        setChar(meta, charKeys, CameraCharacteristics.COLOR_CORRECTION_AVAILABLE_ABERRATION_MODES,
                new int[]{CameraMetadata.COLOR_CORRECTION_ABERRATION_MODE_OFF});
        setChar(meta, charKeys, CameraCharacteristics.EDGE_AVAILABLE_EDGE_MODES,
                new int[]{CameraMetadata.EDGE_MODE_OFF});
        setChar(meta, charKeys, CameraCharacteristics.NOISE_REDUCTION_AVAILABLE_NOISE_REDUCTION_MODES,
                new int[]{CameraMetadata.NOISE_REDUCTION_MODE_OFF});
        setChar(meta, charKeys, CameraCharacteristics.SHADING_AVAILABLE_MODES,
                new int[]{CameraMetadata.SHADING_MODE_OFF});
        setChar(meta, charKeys, CameraCharacteristics.HOT_PIXEL_AVAILABLE_HOT_PIXEL_MODES,
                new int[]{CameraMetadata.HOT_PIXEL_MODE_OFF});
        setChar(meta, charKeys, CameraCharacteristics.STATISTICS_INFO_AVAILABLE_FACE_DETECT_MODES,
                new int[]{CameraMetadata.STATISTICS_FACE_DETECT_MODE_OFF});
        setChar(meta, charKeys, CameraCharacteristics.STATISTICS_INFO_MAX_FACE_COUNT, 0);
        setChar(meta, charKeys, CameraCharacteristics.STATISTICS_INFO_AVAILABLE_LENS_SHADING_MAP_MODES,
                new int[]{CameraMetadata.STATISTICS_LENS_SHADING_MAP_MODE_OFF});
        setChar(meta, charKeys, CameraCharacteristics.STATISTICS_INFO_AVAILABLE_HOT_PIXEL_MAP_MODES,
                new boolean[]{false});
        setChar(meta, charKeys, CameraCharacteristics.TONEMAP_AVAILABLE_TONE_MAP_MODES,
                new int[]{CameraMetadata.TONEMAP_MODE_FAST});
        setChar(meta, charKeys, CameraCharacteristics.TONEMAP_MAX_CURVE_POINTS, 64);

        // JPEG thumbnails
        setChar(meta, charKeys, CameraCharacteristics.JPEG_AVAILABLE_THUMBNAIL_SIZES,
                new Size[]{new Size(0, 0), new Size(160, 120), new Size(320, 240)});

        // StreamConfigurationMap backing arrays (PRIVATE=0x22, YUV=0x23, JPEG=BLOB 0x21, RGBA=0x01)
        List<Size> sizes = supportedSizesFor(cfg);
        int recordCount = OUTPUT_HAL_FORMATS.length * sizes.size();
        int[] streamConfigs = new int[recordCount * 4];
        long[] minDurations = new long[recordCount * 4];
        long[] stallDurations = new long[recordCount * 4];
        int p = 0;
        for (int fmt : OUTPUT_HAL_FORMATS) {
            boolean isJpeg = (fmt == CameraFrameworkAccess.HAL_FORMAT_BLOB);
            for (Size sz : sizes) {
                int sw = sz.getWidth();
                int sh = sz.getHeight();
                streamConfigs[p] = fmt;
                streamConfigs[p + 1] = sw;
                streamConfigs[p + 2] = sh;
                streamConfigs[p + 3] = 0;  // OUTPUT

                minDurations[p] = fmt;
                minDurations[p + 1] = sw;
                minDurations[p + 2] = sh;
                minDurations[p + 3] = minFrameDurNs;

                stallDurations[p] = fmt;
                stallDurations[p + 1] = sw;
                stallDurations[p + 2] = sh;
                stallDurations[p + 3] = isJpeg ? 50_000_000L : 0L;
                p += 4;
            }
        }
        CameraFrameworkAccess.writeIntArray(
                meta, "android.scaler.availableStreamConfigurations", streamConfigs);
        charKeys.add(CameraFrameworkAccess.getTag("android.scaler.availableStreamConfigurations"));
        CameraFrameworkAccess.writeLongArray(
                meta, "android.scaler.availableMinFrameDurations", minDurations);
        charKeys.add(CameraFrameworkAccess.getTag("android.scaler.availableMinFrameDurations"));
        CameraFrameworkAccess.writeLongArray(
                meta, "android.scaler.availableStallDurations", stallDurations);
        charKeys.add(CameraFrameworkAccess.getTag("android.scaler.availableStallDurations"));

        // Pipeline limits & sync latency
        // [RAW=0, PROC=3, PROC_STALLING=1]
        CameraFrameworkAccess.writeIntArray(meta, "android.request.maxNumOutputStreams", new int[]{0, 3, 1});
        charKeys.add(CameraFrameworkAccess.getTag("android.request.maxNumOutputStreams"));
        setChar(meta, charKeys, CameraCharacteristics.REQUEST_MAX_NUM_INPUT_STREAMS, 0);
        setChar(meta, charKeys, CameraCharacteristics.REQUEST_PIPELINE_MAX_DEPTH, (byte) 4);
        setChar(meta, charKeys, CameraCharacteristics.REQUEST_PARTIAL_RESULT_COUNT, 1);
        setChar(meta, charKeys, CameraCharacteristics.SYNC_MAX_LATENCY,
                CameraMetadata.SYNC_MAX_LATENCY_PER_FRAME_CONTROL);

        // Available key lists (generated from actual keys we populate)
        CameraFrameworkAccess.writeIntArray(meta, "android.request.availableSessionKeys", new int[0]);
        charKeys.add(CameraFrameworkAccess.getTag("android.request.availableSessionKeys"));

        int[] reqTags = CameraRequestTemplates.availableRequestTags();
        CameraFrameworkAccess.writeIntArray(meta, "android.request.availableRequestKeys", reqTags);
        charKeys.add(CameraFrameworkAccess.getTag("android.request.availableRequestKeys"));

        int[] resTags = CameraRequestTemplates.availableResultTags();
        CameraFrameworkAccess.writeIntArray(meta, "android.request.availableResultKeys", resTags);
        charKeys.add(CameraFrameworkAccess.getTag("android.request.availableResultKeys"));

        charKeys.add(CameraFrameworkAccess.getTag("android.request.availableCharacteristicsKeys"));
        int[] charKeyArr = new int[charKeys.size()];
        for (int i = 0; i < charKeys.size(); i++) charKeyArr[i] = charKeys.get(i);
        CameraFrameworkAccess.writeIntArray(meta, "android.request.availableCharacteristicsKeys", charKeyArr);

        return meta;
    }

    private static <T> void setChar(Object meta,
                                    List<Integer> keys,
                                    CameraCharacteristics.Key<T> key,
                                    T value) {
        CameraFrameworkAccess.set(meta, key, value);
        keys.add(CameraFrameworkAccess.getTag(key.getName()));
    }
}
