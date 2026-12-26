package dev.artlet.bootstrap;

/**
 * JNI bridge registered by C++ ArtRuntimeBackend.
 * Pushes atomically paired RGBA frames + View tree JSON snapshots to the C++ shared-memory
 * FrameBuffer and reports lifecycle readiness / fatal startup errors.
 */
public final class NativeBridge {
    private NativeBridge() {}

    public static final boolean TRACE_STARTUP = "1".equals(System.getenv("ARTLET_TRACE_STARTUP"));

    /** Same host clock and event format as platform/startup_trace.hpp. Use fixed phase names only. */
    public static void markStartup(String phase) {
        if (TRACE_STARTUP) {
            long ns = nativeMonotonicNs();
            System.err.println("[Artlet][STARTUP] " + ns + " " + phase + " 0");
        }
    }

    public static native void nativeOnReady(String packageName, String activityName, String appLabel);

    public static native boolean nativeWantsAppIcon();

    public static native void nativeSetAppIcon(int width, int height, byte[] rgba);

    public static native void nativeOnError(String message);

    public static native void nativeOnRuntimeError(String source, String detail);

    public static native void nativeOnActivityChanged(String topActivityName, String backstackJson);

    // 1 committed, 0 rejected, -1 requires the regular ARGB conversion.
    public static native int nativeCommitBitmap(android.graphics.Bitmap bitmap, int width, int height,
                                                int layout, String treeJson, long committedInputSeq);

    public static native boolean nativeCommitFrame(int[] argbPixels,
                                                   int width,
                                                   int height,
                                                   String treeJson,
                                                   long committedInputSeq);

    public static native void nativeOnAppTeardownComplete(String remainingNonDaemonThreads);

    public static native boolean nativeWakeInotifyFd(int inotifyFd, String wakeDir);

    public static native void nativeCloseFd(int fd);

    public static final int GPU_EVENT_SYNC_DROPPED = 1;
    public static final int GPU_EVENT_REDRAW_REQUESTED = 2;
    public static final int GPU_EVENT_COMMIT_FAILURE = 3;
    public static final int GPU_EVENT_RECOVERED_SURFACE_LOSS = 4;
    public static final int GPU_EVENT_REJECTED_STALE_FRAME = 5;

    public static native boolean nativeIsGpuRendererSelected();
    public static native boolean nativeWebViewDrawAvailable();
    public static native void nativeSetRequiredGlEsVersion(int version);

    /** Guest Vulkan API version and Android hardware level, or null without qualifying hardware. */
    public static native int[] nativeVulkanFeatures();
    public static native void nativeSetApplicationTargetSdk(int version);

    public static native void nativeSetActiveWindowRenderer(String renderer,
                                                            long surfaceId,
                                                            long rootGeneration);

    public static native android.view.Surface nativeCreateGpuSurface(int width, int height, long[] outSurfaceId);

    public static native boolean nativeResizeGpuSurface(long surfaceId, int width, int height);

    public static native void nativeDestroyGpuSurface(long surfaceId);

    public static native long nativeGetGpuSurfaceFrameNumber(long surfaceId);

    public static native boolean nativeCommitGpuFrame(long surfaceId,
                                                      long rootGeneration,
                                                      long minFrameNumber,
                                                      String treeJson,
                                                      long committedInputSeq);

    public static native void nativeRecordGpuEvent(int eventKind);

    public static native long nativeGetLastFrameFingerprint();

    public static native byte[] nativeReadLastGpuSurfaceRgba(long surfaceId);

    public static native void nativeShutdownGpu();

    public static native dev.artlet.window.HostChildLayer[] nativeSnapshotCompositedLayers(long rootScId);

    public static native int[] nativeReadChildSurfaceArgb(
            long surfaceId, long knownFrameNum, int[] reuse, int[] outWh);

    // Frame scheduling telemetry (opt-in via --vsync-diag / ARTLET_VSYNC_DIAG=1; mirrors frame_telemetry.hpp).
    public static final int FRAME_CAUSE_UNKNOWN = 0;
    public static final int FRAME_CAUSE_REALTIME_VSYNC = 1;
    public static final int FRAME_CAUSE_CONTROLLED_PUMP = 2;
    public static final int FRAME_CAUSE_CTL_GESTURE_PUMP = 3;
    public static final int FRAME_CAUSE_CTL_FORCED_COMMIT = 4;
    public static final int FRAME_CAUSE_WAIT_IDLE_FORCED = 5;
    public static final int FRAME_CAUSE_ACTIVITY_TRANSITION = 6;
    public static final int FRAME_CAUSE_RENDERER_RETRY = 7;
    public static final int FRAME_CAUSE_INTERACTIVE_VSYNC = 8;

    public static final int VSYNC_SOURCE_SOFTWARE = 1;
    public static final int VSYNC_SOURCE_CONTROLLED = 2;
    public static final int VSYNC_SOURCE_HOST_DISPLAY = 3;

    public static final int VSYNC_FLAG_PUMPED_SYNC = 1;
    public static final int VSYNC_FLAG_ANOMALY = 2;

    public static native boolean nativeIsVsyncDiagEnabled();

    public static native void nativeRecordVsyncEvent(long generation,
                                                     long slot,
                                                     long vsyncId,
                                                     long requestNs,
                                                     long scheduledNs,
                                                     long wakeNs,
                                                     long dispatchNs,
                                                     long missedSlots,
                                                     int receiverCount,
                                                     int sourceKind,
                                                     int flags);

    public static native void nativePrepareFrameCommit(int cause,
                                                       long vsyncId,
                                                       long intendedVsyncNs,
                                                       long traversalStartNs,
                                                       long drawStartNs,
                                                       long treeDumpNs);

    // Cross-platform host VSync timeline & MessageQueue wakeup FD bridge (host_vsync.hpp).
    public static native long nativeMonotonicNs();

    public static native int nativeVsyncInit(boolean controlled);

    public static native int nativeVulkanWakeFd(boolean enable);

    public static native long nativeConsumeVulkanFrame();

    public static native void nativeVsyncShutdown();

    public static native void nativeVsyncSchedule();

    public static native void nativeVsyncCancel();

    public static native boolean nativeVsyncConsumeDue(long[] outPulse11);

    public static native void nativeVsyncConsumePump(long[] outPulse11);

    public static native void nativeVsyncQueryLatest(long[] outPulse11);

    public static native float nativeVsyncGetRefreshHz();

    public static native long nativeVsyncGetFrameIntervalNs();

    public static native void nativeVsyncSetPaused(boolean paused);

    public static native void nativeAckInputSeq(long inputSeq);

    public static native void nativeAckInputSeqs(long[] inputSeqs);

    public static native void nativeSetPendingCommitInputSeqs(long[] inputSeqs);

    // Desktop UX bridges (SDL3 pointer icon, IME anchor rect, and bidirectional clipboard).
    public static native void nativeSetPointerIcon(int pointerIconType);

    public static native void nativeSetImeFocusRect(int left, int top, int right, int bottom);

    public static native String nativeGetHostClipboardText();

    public static native void nativeSetHostClipboardText(String text);

    public static native void nativeOnDisplayChanged(int width,
                                                     int height,
                                                     int dpi,
                                                     boolean freeform,
                                                     boolean handlesResizeInPlace);

    public static native String[] nativeShowFileDialog(String mode,
                                                       String mimeType,
                                                       String defaultName);
}
