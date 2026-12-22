package dev.artlet.services.camera;

import android.graphics.Rect;
import android.hardware.camera2.CameraMetadata;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.CaptureResult;
import android.util.Range;
import android.util.Size;

import dev.artlet.services.VirtualDeviceConfig;

/**
 * Generates default CaptureRequest templates and the corresponding
 * availableRequestKeys / availableResultKeys tag lists from a single source of truth.
 */
public final class CameraRequestTemplates {
    private static final String[] REQUEST_KEY_NAMES = {
            CaptureRequest.COLOR_CORRECTION_ABERRATION_MODE.getName(),
            CaptureRequest.CONTROL_AE_ANTIBANDING_MODE.getName(),
            CaptureRequest.CONTROL_AE_EXPOSURE_COMPENSATION.getName(),
            CaptureRequest.CONTROL_AE_LOCK.getName(),
            CaptureRequest.CONTROL_AE_MODE.getName(),
            CaptureRequest.CONTROL_AE_PRECAPTURE_TRIGGER.getName(),
            CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE.getName(),
            CaptureRequest.CONTROL_AF_MODE.getName(),
            CaptureRequest.CONTROL_AF_TRIGGER.getName(),
            CaptureRequest.CONTROL_AWB_LOCK.getName(),
            CaptureRequest.CONTROL_AWB_MODE.getName(),
            CaptureRequest.CONTROL_CAPTURE_INTENT.getName(),
            CaptureRequest.CONTROL_EFFECT_MODE.getName(),
            CaptureRequest.CONTROL_ENABLE_ZSL.getName(),
            CaptureRequest.CONTROL_MODE.getName(),
            CaptureRequest.CONTROL_SCENE_MODE.getName(),
            CaptureRequest.CONTROL_VIDEO_STABILIZATION_MODE.getName(),
            CaptureRequest.CONTROL_ZOOM_RATIO.getName(),
            CaptureRequest.EDGE_MODE.getName(),
            CaptureRequest.FLASH_MODE.getName(),
            CaptureRequest.HOT_PIXEL_MODE.getName(),
            CaptureRequest.JPEG_ORIENTATION.getName(),
            CaptureRequest.JPEG_QUALITY.getName(),
            CaptureRequest.JPEG_THUMBNAIL_QUALITY.getName(),
            CaptureRequest.JPEG_THUMBNAIL_SIZE.getName(),
            CaptureRequest.LENS_OPTICAL_STABILIZATION_MODE.getName(),
            CaptureRequest.NOISE_REDUCTION_MODE.getName(),
            CaptureRequest.SCALER_CROP_REGION.getName(),
            CaptureRequest.SENSOR_TEST_PATTERN_MODE.getName(),
            CaptureRequest.SHADING_MODE.getName(),
            CaptureRequest.STATISTICS_FACE_DETECT_MODE.getName(),
            CaptureRequest.STATISTICS_HOT_PIXEL_MAP_MODE.getName(),
            CaptureRequest.STATISTICS_LENS_SHADING_MAP_MODE.getName(),
            CaptureRequest.TONEMAP_MODE.getName(),
    };

    private static final String[] RESULT_KEY_NAMES = {
            CaptureResult.COLOR_CORRECTION_ABERRATION_MODE.getName(),
            CaptureResult.CONTROL_AE_ANTIBANDING_MODE.getName(),
            CaptureResult.CONTROL_AE_EXPOSURE_COMPENSATION.getName(),
            CaptureResult.CONTROL_AE_LOCK.getName(),
            CaptureResult.CONTROL_AE_MODE.getName(),
            CaptureResult.CONTROL_AE_PRECAPTURE_TRIGGER.getName(),
            CaptureResult.CONTROL_AE_STATE.getName(),
            CaptureResult.CONTROL_AE_TARGET_FPS_RANGE.getName(),
            CaptureResult.CONTROL_AF_MODE.getName(),
            CaptureResult.CONTROL_AF_STATE.getName(),
            CaptureResult.CONTROL_AF_TRIGGER.getName(),
            CaptureResult.CONTROL_AWB_LOCK.getName(),
            CaptureResult.CONTROL_AWB_MODE.getName(),
            CaptureResult.CONTROL_AWB_STATE.getName(),
            CaptureResult.CONTROL_CAPTURE_INTENT.getName(),
            CaptureResult.CONTROL_EFFECT_MODE.getName(),
            CaptureResult.CONTROL_ENABLE_ZSL.getName(),
            CaptureResult.CONTROL_MODE.getName(),
            CaptureResult.CONTROL_SCENE_MODE.getName(),
            CaptureResult.CONTROL_VIDEO_STABILIZATION_MODE.getName(),
            CaptureResult.CONTROL_ZOOM_RATIO.getName(),
            CaptureResult.EDGE_MODE.getName(),
            CaptureResult.FLASH_MODE.getName(),
            CaptureResult.FLASH_STATE.getName(),
            CaptureResult.HOT_PIXEL_MODE.getName(),
            CaptureResult.JPEG_ORIENTATION.getName(),
            CaptureResult.JPEG_QUALITY.getName(),
            CaptureResult.JPEG_THUMBNAIL_QUALITY.getName(),
            CaptureResult.JPEG_THUMBNAIL_SIZE.getName(),
            CaptureResult.LENS_APERTURE.getName(),
            CaptureResult.LENS_FILTER_DENSITY.getName(),
            CaptureResult.LENS_FOCAL_LENGTH.getName(),
            CaptureResult.LENS_FOCUS_DISTANCE.getName(),
            CaptureResult.LENS_OPTICAL_STABILIZATION_MODE.getName(),
            CaptureResult.LENS_STATE.getName(),
            CaptureResult.NOISE_REDUCTION_MODE.getName(),
            CaptureResult.REQUEST_PIPELINE_DEPTH.getName(),
            CaptureResult.SCALER_CROP_REGION.getName(),
            CaptureResult.SENSOR_EXPOSURE_TIME.getName(),
            CaptureResult.SENSOR_FRAME_DURATION.getName(),
            CaptureResult.SENSOR_SENSITIVITY.getName(),
            CaptureResult.SENSOR_TEST_PATTERN_MODE.getName(),
            CaptureResult.SENSOR_TIMESTAMP.getName(),
            CaptureResult.SHADING_MODE.getName(),
            CaptureResult.STATISTICS_FACE_DETECT_MODE.getName(),
            CaptureResult.STATISTICS_HOT_PIXEL_MAP_MODE.getName(),
            CaptureResult.STATISTICS_LENS_SHADING_MAP_MODE.getName(),
            CaptureResult.STATISTICS_SCENE_FLICKER.getName(),
            CaptureResult.TONEMAP_MODE.getName(),
    };

    private CameraRequestTemplates() {}

    public static int[] availableRequestTags() {
        return tagsFor(REQUEST_KEY_NAMES);
    }

    public static int[] availableResultTags() {
        return tagsFor(RESULT_KEY_NAMES);
    }

    private static int[] tagsFor(String[] names) {
        int[] out = new int[names.length];
        for (int i = 0; i < names.length; i++) {
            out[i] = CameraFrameworkAccess.getTag(names[i]);
        }
        return out;
    }

    public static Object createDefaultRequest(VirtualDeviceConfig.CameraEntry cfg, int templateId) {
        int captureIntent;
        int defaultAfMode;
        switch (templateId) {
            case CameraFrameworkAccess.TEMPLATE_PREVIEW:
                captureIntent = CameraMetadata.CONTROL_CAPTURE_INTENT_PREVIEW;
                defaultAfMode = cfg.front
                        ? CameraMetadata.CONTROL_AF_MODE_OFF
                        : CameraMetadata.CONTROL_AF_MODE_CONTINUOUS_PICTURE;
                break;
            case CameraFrameworkAccess.TEMPLATE_STILL_CAPTURE:
                captureIntent = CameraMetadata.CONTROL_CAPTURE_INTENT_STILL_CAPTURE;
                defaultAfMode = cfg.front
                        ? CameraMetadata.CONTROL_AF_MODE_OFF
                        : CameraMetadata.CONTROL_AF_MODE_CONTINUOUS_PICTURE;
                break;
            case CameraFrameworkAccess.TEMPLATE_RECORD:
                captureIntent = CameraMetadata.CONTROL_CAPTURE_INTENT_VIDEO_RECORD;
                defaultAfMode = cfg.front
                        ? CameraMetadata.CONTROL_AF_MODE_OFF
                        : CameraMetadata.CONTROL_AF_MODE_CONTINUOUS_VIDEO;
                break;
            case CameraFrameworkAccess.TEMPLATE_VIDEO_SNAPSHOT:
                captureIntent = CameraMetadata.CONTROL_CAPTURE_INTENT_VIDEO_SNAPSHOT;
                defaultAfMode = cfg.front
                        ? CameraMetadata.CONTROL_AF_MODE_OFF
                        : CameraMetadata.CONTROL_AF_MODE_CONTINUOUS_VIDEO;
                break;
            default:
                throw CameraFrameworkAccess.serviceSpecific(
                        CameraFrameworkAccess.ERROR_ILLEGAL_ARGUMENT,
                        "Unsupported capture request template: " + templateId);
        }

        int fps = cfg.fps > 0 ? cfg.fps : 30;
        Object meta = CameraFrameworkAccess.newMetadataNative();
        CameraFrameworkAccess.setCameraId(meta, cfg.numericId);

        CameraFrameworkAccess.set(meta, CaptureRequest.CONTROL_MODE, CameraMetadata.CONTROL_MODE_AUTO);
        CameraFrameworkAccess.set(meta, CaptureRequest.CONTROL_CAPTURE_INTENT, captureIntent);
        CameraFrameworkAccess.set(meta, CaptureRequest.CONTROL_AE_MODE, CameraMetadata.CONTROL_AE_MODE_ON);
        CameraFrameworkAccess.set(meta, CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, new Range<>(fps, fps));
        CameraFrameworkAccess.set(meta, CaptureRequest.CONTROL_AE_ANTIBANDING_MODE,
                CameraMetadata.CONTROL_AE_ANTIBANDING_MODE_AUTO);
        CameraFrameworkAccess.set(meta, CaptureRequest.CONTROL_AE_PRECAPTURE_TRIGGER,
                CameraMetadata.CONTROL_AE_PRECAPTURE_TRIGGER_IDLE);
        CameraFrameworkAccess.set(meta, CaptureRequest.CONTROL_AE_LOCK, Boolean.FALSE);
        CameraFrameworkAccess.set(meta, CaptureRequest.CONTROL_AE_EXPOSURE_COMPENSATION, 0);
        CameraFrameworkAccess.set(meta, CaptureRequest.CONTROL_AF_MODE, defaultAfMode);
        CameraFrameworkAccess.set(meta, CaptureRequest.CONTROL_AF_TRIGGER,
                CameraMetadata.CONTROL_AF_TRIGGER_IDLE);
        CameraFrameworkAccess.set(meta, CaptureRequest.CONTROL_AWB_MODE, CameraMetadata.CONTROL_AWB_MODE_AUTO);
        CameraFrameworkAccess.set(meta, CaptureRequest.CONTROL_AWB_LOCK, Boolean.FALSE);
        CameraFrameworkAccess.set(meta, CaptureRequest.CONTROL_EFFECT_MODE, CameraMetadata.CONTROL_EFFECT_MODE_OFF);
        CameraFrameworkAccess.set(meta, CaptureRequest.CONTROL_SCENE_MODE, CameraMetadata.CONTROL_SCENE_MODE_DISABLED);
        CameraFrameworkAccess.set(meta, CaptureRequest.CONTROL_VIDEO_STABILIZATION_MODE,
                CameraMetadata.CONTROL_VIDEO_STABILIZATION_MODE_OFF);
        CameraFrameworkAccess.set(meta, CaptureRequest.CONTROL_ENABLE_ZSL, Boolean.FALSE);
        CameraFrameworkAccess.set(meta, CaptureRequest.CONTROL_ZOOM_RATIO, 1.0f);
        CameraFrameworkAccess.set(meta, CaptureRequest.FLASH_MODE, CameraMetadata.FLASH_MODE_OFF);
        CameraFrameworkAccess.set(meta, CaptureRequest.SCALER_CROP_REGION,
                new Rect(0, 0, cfg.width, cfg.height));
        CameraFrameworkAccess.set(meta, CaptureRequest.COLOR_CORRECTION_ABERRATION_MODE,
                CameraMetadata.COLOR_CORRECTION_ABERRATION_MODE_OFF);
        CameraFrameworkAccess.set(meta, CaptureRequest.EDGE_MODE, CameraMetadata.EDGE_MODE_OFF);
        CameraFrameworkAccess.set(meta, CaptureRequest.HOT_PIXEL_MODE, CameraMetadata.HOT_PIXEL_MODE_OFF);
        CameraFrameworkAccess.set(meta, CaptureRequest.NOISE_REDUCTION_MODE,
                CameraMetadata.NOISE_REDUCTION_MODE_OFF);
        CameraFrameworkAccess.set(meta, CaptureRequest.SHADING_MODE, CameraMetadata.SHADING_MODE_OFF);
        CameraFrameworkAccess.set(meta, CaptureRequest.TONEMAP_MODE, CameraMetadata.TONEMAP_MODE_FAST);
        CameraFrameworkAccess.set(meta, CaptureRequest.LENS_OPTICAL_STABILIZATION_MODE,
                CameraMetadata.LENS_OPTICAL_STABILIZATION_MODE_OFF);
        CameraFrameworkAccess.set(meta, CaptureRequest.SENSOR_TEST_PATTERN_MODE,
                CameraMetadata.SENSOR_TEST_PATTERN_MODE_OFF);
        CameraFrameworkAccess.set(meta, CaptureRequest.STATISTICS_FACE_DETECT_MODE,
                CameraMetadata.STATISTICS_FACE_DETECT_MODE_OFF);
        CameraFrameworkAccess.set(meta, CaptureRequest.STATISTICS_HOT_PIXEL_MAP_MODE, Boolean.FALSE);
        CameraFrameworkAccess.set(meta, CaptureRequest.STATISTICS_LENS_SHADING_MAP_MODE,
                CameraMetadata.STATISTICS_LENS_SHADING_MAP_MODE_OFF);
        CameraFrameworkAccess.set(meta, CaptureRequest.JPEG_QUALITY, (byte) 95);
        CameraFrameworkAccess.set(meta, CaptureRequest.JPEG_ORIENTATION, 0);
        CameraFrameworkAccess.set(meta, CaptureRequest.JPEG_THUMBNAIL_QUALITY, (byte) 90);
        CameraFrameworkAccess.set(meta, CaptureRequest.JPEG_THUMBNAIL_SIZE, new Size(160, 120));
        return meta;
    }
}
