package dev.artlet.services.camera;

import android.hardware.camera2.CameraMetadata;

/**
 * Deterministic per-device 3A (AF / AE / AWB) state machine.
 * Persists trigger transitions across requests so CameraX CapturePipeline and
 * Camera2 still-capture flows observe expected ACTIVE_SCAN -> FOCUSED_LOCKED and
 * PRECAPTURE -> CONVERGED progressions without ever stalling.
 */
public final class Camera3AState {
    private final boolean mFixedFocus;
    private int mAfState;
    private int mAeState = CameraMetadata.CONTROL_AE_STATE_CONVERGED;
    private int mAwbState = CameraMetadata.CONTROL_AWB_STATE_CONVERGED;

    private boolean mAfScanPending = false;
    private boolean mAfLocked = false;
    private boolean mAePrecapturePending = false;

    public Camera3AState(boolean fixedFocus) {
        mFixedFocus = fixedFocus;
        mAfState = fixedFocus
                ? CameraMetadata.CONTROL_AF_STATE_INACTIVE
                : CameraMetadata.CONTROL_AF_STATE_PASSIVE_FOCUSED;
    }

    public static final class StepResult {
        public final int afState;
        public final int aeState;
        public final int awbState;

        StepResult(int afState, int aeState, int awbState) {
            this.afState = afState;
            this.aeState = aeState;
            this.awbState = awbState;
        }
    }

    public synchronized StepResult advance(int afMode,
                                           int afTrigger,
                                           int aePrecaptureTrigger,
                                           boolean aeLock,
                                           boolean awbLock) {
        // ---- AF state machine ----
        if (mFixedFocus || afMode == CameraMetadata.CONTROL_AF_MODE_OFF) {
            mAfScanPending = false;
            mAfLocked = false;
            mAfState = CameraMetadata.CONTROL_AF_STATE_INACTIVE;
        } else if (afTrigger == CameraMetadata.CONTROL_AF_TRIGGER_CANCEL) {
            mAfScanPending = false;
            mAfLocked = false;
            mAfState = CameraMetadata.CONTROL_AF_STATE_INACTIVE;
        } else if (afTrigger == CameraMetadata.CONTROL_AF_TRIGGER_START) {
            mAfScanPending = true;
            mAfLocked = false;
            mAfState = CameraMetadata.CONTROL_AF_STATE_ACTIVE_SCAN;
        } else if (mAfScanPending) {
            // Converge immediately on the very next frame after ACTIVE_SCAN.
            mAfScanPending = false;
            mAfLocked = true;
            mAfState = CameraMetadata.CONTROL_AF_STATE_FOCUSED_LOCKED;
        } else if (mAfLocked) {
            mAfState = CameraMetadata.CONTROL_AF_STATE_FOCUSED_LOCKED;
        } else if (afMode == CameraMetadata.CONTROL_AF_MODE_CONTINUOUS_PICTURE
                || afMode == CameraMetadata.CONTROL_AF_MODE_CONTINUOUS_VIDEO) {
            mAfState = CameraMetadata.CONTROL_AF_STATE_PASSIVE_FOCUSED;
        } else {
            mAfState = CameraMetadata.CONTROL_AF_STATE_INACTIVE;
        }

        // ---- AE state machine (no flash: never report FLASH_REQUIRED) ----
        if (aePrecaptureTrigger == CameraMetadata.CONTROL_AE_PRECAPTURE_TRIGGER_START) {
            mAePrecapturePending = true;
            mAeState = CameraMetadata.CONTROL_AE_STATE_PRECAPTURE;
        } else if (aePrecaptureTrigger == CameraMetadata.CONTROL_AE_PRECAPTURE_TRIGGER_CANCEL) {
            mAePrecapturePending = false;
            mAeState = aeLock
                    ? CameraMetadata.CONTROL_AE_STATE_LOCKED
                    : CameraMetadata.CONTROL_AE_STATE_CONVERGED;
        } else if (mAePrecapturePending) {
            mAePrecapturePending = false;
            mAeState = aeLock
                    ? CameraMetadata.CONTROL_AE_STATE_LOCKED
                    : CameraMetadata.CONTROL_AE_STATE_CONVERGED;
        } else if (aeLock) {
            mAeState = CameraMetadata.CONTROL_AE_STATE_LOCKED;
        } else {
            mAeState = CameraMetadata.CONTROL_AE_STATE_CONVERGED;
        }

        // ---- AWB state machine ----
        mAwbState = awbLock
                ? CameraMetadata.CONTROL_AWB_STATE_LOCKED
                : CameraMetadata.CONTROL_AWB_STATE_CONVERGED;

        return new StepResult(mAfState, mAeState, mAwbState);
    }
}
