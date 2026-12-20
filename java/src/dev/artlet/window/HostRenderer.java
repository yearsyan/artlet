package dev.artlet.window;

import android.view.Surface;
import android.view.View;

import java.util.function.Supplier;

/**
 * Window-level rendering strategy owned by HostViewRoot.
 * Keeps the deterministic CPU Bitmap path (HostSoftwareRenderer) cleanly separated from the
 * hardware-accelerated ThreadedRenderer + Skia Ganesh GLES path (HostHardwareRenderer).
 */
public interface HostRenderer {
    enum DrawResult {
        COMMITTED,
        SKIPPED_CLEAN,
        RETRY_PENDING,
        INACTIVE,
        FAILED
    }

    final class FrameTimingInfo {
        public final boolean fromChoreographer;
        public final long vsyncId;
        public final long intendedVsyncNs;
        public final long deadlineNs;
        public final long expectedPresentationNs;
        public final long frameIntervalNs;

        public FrameTimingInfo(boolean fromChoreographer,
                               long vsyncId,
                               long intendedVsyncNs,
                               long deadlineNs,
                               long expectedPresentationNs,
                               long frameIntervalNs) {
            this.fromChoreographer = fromChoreographer;
            this.vsyncId = vsyncId;
            this.intendedVsyncNs = intendedVsyncNs;
            this.deadlineNs = deadlineNs;
            this.expectedPresentationNs = expectedPresentationNs;
            this.frameIntervalNs = frameIntervalNs;
        }
    }

    String name();

    boolean isHardwareAccelerated();

    Surface getSurface();

    long getSurfaceId();

    int getWidth();

    int getHeight();

    boolean isValid();

    void configureAttachInfo(Object attachInfo, View rootView);

    void setupForRoot(Object attachInfo);

    boolean resize(int width, int height, Object attachInfo);

    void setActive(boolean active);

    boolean hasPendingRedraw();

    void unregisterFrameMetricsObservers(View rootView);

    void destroySubtreeResources(View rootView);

    default void destroyWindowHardwareResources(View decorView) {
        destroySubtreeResources(decorView);
    }

    DrawResult drawAndCommit(HostWindowScene scene,
                             long drawingTimeMs,
                             long traversalStartNs,
                             FrameTimingInfo frameTiming,
                             long rootGeneration,
                             long inputSeq,
                             boolean forceRender,
                             Supplier<String> treeJsonSupplier);

    void release(View decorView);
}
