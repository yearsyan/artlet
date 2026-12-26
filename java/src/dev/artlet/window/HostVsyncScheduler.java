package dev.artlet.window;

import android.os.Handler;
import android.os.Looper;
import android.os.MessageQueue;
import android.os.SystemClock;

import dev.artlet.bootstrap.ArtletBootstrap;
import dev.artlet.bootstrap.NativeBridge;

import java.io.FileDescriptor;
import java.lang.ref.WeakReference;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicLong;

/**
 * Absolute-timeline VSYNC scheduler backing android.view.DisplayEventReceiver native hooks.
 *
 * Uses a shared monotonic VsyncTimeline T(n) = T0 + floor(n * 1e9 * den / num) driven by a
 * one-shot timer FD registered directly on Android's main MessageQueue (timerfd on Linux,
 * kqueue on macOS). Standalone Java probes without NativeBridge use an asynchronous Handler.
 */
public final class HostVsyncScheduler {
    public static final long FRAME_INTERVAL_NS = 16_666_667L;
    private static final int PULSE_BUF_LEN = 11;

    private static final Object LOCK = new Object();
    private static final AtomicLong sNextHandle = new AtomicLong(1L);
    private static final AtomicLong sDeliveredCount = new AtomicLong(0L);
    private static final LinkedHashMap<Long, ReceiverEntry> sReceivers = new LinkedHashMap<>();

    // Shared reusable buffer for main-Looper FD wakeup / sync pump consumption (zero hot alloc).
    private static final long[] sMainPulseBuf = new long[PULSE_BUF_LEN];
    // Main Looper only. Capture the receiver requested by a Vulkan traversal,
    // never an application's unrelated request for the next display pulse.
    private static boolean sSchedulingVulkan;
    private static ReceiverEntry sVulkanReceiver;

    private static volatile Looper sMainLooper;
    private static volatile Handler sMainHandler;
    private static volatile Handler sAsyncHandler;
    private static volatile boolean sControlledClock = false;
    private static volatile boolean sPaused = false;
    private static volatile boolean sShutdown = false;
    private static volatile boolean sDiagEnabled = false;
    private static volatile boolean sNativeEngineAttached = false;
    private static volatile long sClockOffsetNs = 0L;

    private static FileDescriptor sWakeFdObj;
    private static FileDescriptor sVulkanWakeFd;
    private static MessageQueue sWakeQueue;

    // Active pulse metadata exposed to HostViewRoot & HostHardwareRenderer for the current frame.
    private static volatile long sActiveVsyncId = 0L;
    private static volatile long sActiveIntendedVsyncNs = 0L;
    private static volatile long sActiveDeadlineNs = 0L;
    private static volatile long sActivePresentationNs = 0L;
    private static volatile long sActiveFrameIntervalNs = FRAME_INTERVAL_NS;
    private static volatile int sActiveDispatchCause = NativeBridge.FRAME_CAUSE_REALTIME_VSYNC;
    private static final AtomicInteger sInFlightChoreographerFrames = new AtomicInteger(0);
    private static final Runnable sCompleteInFlightFrameRunnable = () -> {
        int cur;
        do {
            cur = sInFlightChoreographerFrames.get();
            if (cur <= 0) return;
        } while (!sInFlightChoreographerFrames.compareAndSet(cur, cur - 1));
    };

    private static final AtomicLong sControlledTimeNs = new AtomicLong(0L);

    // Pure-Java absolute timeline fallback state (used only if NativeBridge FD engine is absent).
    private static long sFbEpochNs = 0L;
    private static long sFbLastDeliveredSlot = -1L;
    private static long sFbLastDeliveredTsNs = 0L;
    private static long sFbVsyncIdSeq = 1L;
    private static boolean sFbArmed = false;
    private static long sFbArmedTargetSlot = -1L;
    private static long sFbArmedTargetNs = 0L;
    private static long sFbFirstRequestNs = 0L;
    private static long sFbArmGen = 0L;

    private static volatile boolean sReflectInit = false;
    private static Class<?> sDerClass;
    private static Class<?> sVsyncDataClass;
    private static Constructor<?> sVsyncDataCtor;
    private static Field sFrameIntervalField;
    private static Field sFrameTimelinesField;
    private static Field sFrameTimelinesLenField;
    private static Field sPreferredIdxField;
    private static Field sTimelineVsyncIdField;
    private static Field sTimelineDeadlineField;
    private static Field sTimelinePresentationField;
    private static Method sOnVsyncMethod;

    private static final class ReceiverEntry {
        final long handle;
        final WeakReference<?> receiverRef;
        final WeakReference<?> vsyncDataRef;
        boolean pending = false;
        boolean disposed = false;
        int frameCounter = 0;
        long lastRealtimeNs = 0L;

        ReceiverEntry(long handle, WeakReference<?> receiverRef, WeakReference<?> vsyncDataRef) {
            this.handle = handle;
            this.receiverRef = receiverRef;
            this.vsyncDataRef = vsyncDataRef;
        }
    }

    private HostVsyncScheduler() {}

    /**
     * Attaches the VSync scheduler to Android's main Looper and binds the native absolute-timer
     * wakeup FD directly into MessageQueue.addOnFileDescriptorEventListener().
     */
    public static void attachToMainLooper(Looper mainLooper, Handler mainHandler, boolean controlled) {
        synchronized (LOCK) {
            sShutdown = false;
            sPaused = false;
            sMainLooper = mainLooper;
            sMainHandler = mainHandler;
            sAsyncHandler = createAsyncHandler(mainLooper, mainHandler);
            sControlledClock = controlled;
            if (controlled) {
                sControlledTimeNs.set(System.nanoTime());
            }
            resetFallbackTimelineLocked();
        }
        calibrateClockOffset();
        attachNativeFdLocked(mainLooper, controlled);
    }

    public static void setMainHandler(Handler handler) {
        synchronized (LOCK) {
            sShutdown = false;
            sMainHandler = handler;
            if (handler != null) {
                sMainLooper = handler.getLooper();
                sAsyncHandler = createAsyncHandler(sMainLooper, handler);
            }
        }
    }

    public static void setControlledClock(boolean controlled) {
        synchronized (LOCK) {
            sControlledClock = controlled;
            if (controlled) {
                sControlledTimeNs.set(System.nanoTime());
            }
        }
    }

    public static boolean isControlledClock() {
        return sControlledClock;
    }

    public static boolean isPaused() {
        return sPaused;
    }

    public static void setPaused(boolean paused) {
        synchronized (LOCK) {
            if (sPaused == paused) {
                return;
            }
            sPaused = paused;
            if (sNativeEngineAttached) {
                try {
                    NativeBridge.nativeVsyncSetPaused(paused);
                    if (!paused && !sControlledClock && !sShutdown && hasAnyPendingLocked()) {
                        NativeBridge.nativeVsyncSchedule();
                    }
                } catch (Throwable ignored) {
                    // Standalone probe without NativeBridge.
                }
            } else if (paused) {
                cancelFallbackTimerLocked();
            } else if (!sControlledClock && !sShutdown && hasAnyPendingLocked()) {
                armFallbackTimerLocked();
            }
        }
    }

    public static void refreshDiagFlag() {
        try {
            sDiagEnabled = NativeBridge.nativeIsVsyncDiagEnabled();
        } catch (Throwable ignored) {
            sDiagEnabled = false;
        }
    }

    public static boolean isDiagEnabled() {
        return sDiagEnabled;
    }

    public static long getClockOffsetNs() {
        return sClockOffsetNs;
    }

    public static long getActiveVsyncId() {
        return sActiveVsyncId;
    }

    public static long getActiveIntendedVsyncNs() {
        return sActiveIntendedVsyncNs;
    }

    public static long getActiveDeadlineNs() {
        return sActiveDeadlineNs;
    }

    public static long getActivePresentationNs() {
        return sActivePresentationNs;
    }

    public static long getActiveFrameIntervalNs() {
        return sActiveFrameIntervalNs;
    }

    public static int getActiveDispatchCause() {
        return sActiveDispatchCause;
    }

    public static float getRefreshRateHz() {
        if (sNativeEngineAttached) {
            try {
                float hz = NativeBridge.nativeVsyncGetRefreshHz();
                if (hz >= 15.0f && hz <= 360.0f) {
                    return hz;
                }
            } catch (Throwable ignored) {
                // Fall back to 60Hz.
            }
        }
        return 60.0f;
    }

    public static long getFrameIntervalNs() {
        if (sNativeEngineAttached) {
            try {
                long iv = NativeBridge.nativeVsyncGetFrameIntervalNs();
                if (iv > 0L) {
                    return iv;
                }
            } catch (Throwable ignored) {
                // Fall back to 60Hz interval.
            }
        }
        return FRAME_INTERVAL_NS;
    }

    public static long currentVsyncTimeNanos() {
        return sControlledClock ? sControlledTimeNs.get() : System.nanoTime();
    }

    public static void advanceControlledClockNs(long deltaNs) {
        if (deltaNs > 0L) {
            sControlledTimeNs.addAndGet(deltaNs);
        }
    }

    public static boolean hasPendingVsync() {
        synchronized (LOCK) {
            return hasAnyPendingLocked();
        }
    }

    public static boolean hasInFlightChoreographerFrame() {
        return sInFlightChoreographerFrames.get() > 0;
    }

    public static long getDeliveredVsyncCount() {
        return sDeliveredCount.get();
    }

    public static void shutdown() {
        FileDescriptor wakeFd;
        FileDescriptor vulkanWakeFd;
        MessageQueue wakeQueue;
        boolean wasNative;
        Handler asyncH;
        synchronized (LOCK) {
            sShutdown = true;
            sPaused = false;
            sControlledClock = false;
            for (ReceiverEntry entry : sReceivers.values()) {
                entry.pending = false;
                entry.disposed = true;
            }
            sReceivers.clear();
            wakeFd = sWakeFdObj;
            vulkanWakeFd = sVulkanWakeFd;
            sVulkanWakeFd = null;
            wakeQueue = sWakeQueue;
            sWakeFdObj = null;
            sWakeQueue = null;
            wasNative = sNativeEngineAttached;
            sNativeEngineAttached = false;
            asyncH = sAsyncHandler;
            sInFlightChoreographerFrames.set(0);
            resetFallbackTimelineLocked();
        }
        if (asyncH != null) {
            asyncH.removeCallbacksAndMessages(FALLBACK_MSG_TOKEN);
        }
        // Remove the FD listener from MessageQueue BEFORE closing the native FD in C++.
        if (wakeQueue != null && vulkanWakeFd != null) {
            try {
                wakeQueue.removeOnFileDescriptorEventListener(vulkanWakeFd);
            } catch (RuntimeException ignored) {
                // The Looper may already have quit.
            } finally {
                clearRawFd(vulkanWakeFd);
                NativeBridge.nativeVulkanWakeFd(false);
            }
        }
        if (wakeQueue != null && wakeFd != null) {
            try {
                wakeQueue.removeOnFileDescriptorEventListener(wakeFd);
            } catch (Throwable ignored) {
                // Best-effort removal on teardown.
            }
            clearRawFd(wakeFd);
        }
        if (wasNative) {
            try {
                NativeBridge.nativeVsyncShutdown();
            } catch (Throwable ignored) {
                // Standalone probe without NativeBridge.
            }
        }
    }

    /**
     * Called from C++ DisplayEventReceiver.nativeInit JNI bridge.
     */
    public static long registerReceiver(WeakReference<?> receiverRef, WeakReference<?> vsyncDataRef) {
        ensureReflection();
        long handle = sNextHandle.getAndIncrement();
        synchronized (LOCK) {
            if (!sShutdown) {
                sReceivers.put(handle, new ReceiverEntry(handle, receiverRef, vsyncDataRef));
            }
        }
        return handle;
    }

    /**
     * Called from C++ DisplayEventReceiver finalizer when a receiver is disposed/GC'd.
     */
    public static void disposeReceiver(long handle) {
        synchronized (LOCK) {
            ReceiverEntry entry = sReceivers.remove(handle);
            if (entry != null) {
                entry.disposed = true;
                entry.pending = false;
                if (!hasAnyPendingLocked()) {
                    cancelTimerLocked();
                }
            }
        }
    }

    /**
     * Called from C++ DisplayEventReceiver.nativeScheduleVsync JNI bridge.
     */
    public static void scheduleVsync(long handle) {
        synchronized (LOCK) {
            if (sShutdown) {
                return;
            }
            ReceiverEntry entry = sReceivers.get(handle);
            if (entry == null || entry.disposed) {
                return;
            }
            if (entry.pending) {
                return;
            }
            entry.pending = true;
            if (!sControlledClock && !sPaused) {
                if (Looper.myLooper() == sMainLooper && sSchedulingVulkan) {
                    sVulkanReceiver = entry;
                }
                armTimerLocked();
            }
        }
    }

    /**
     * Called from C++ DisplayEventReceiver.nativeGetLatestVsyncEventData JNI bridge.
     * Returns a coherent upcoming timeline derived from the shared VsyncTimeline.
     */
    public static Object getLatestVsyncEventData(long handle) {
        ensureReflection();
        Object existing = null;
        synchronized (LOCK) {
            ReceiverEntry entry = sReceivers.get(handle);
            if (entry != null && entry.vsyncDataRef != null) {
                existing = entry.vsyncDataRef.get();
            }
        }
        Object data = existing != null ? existing : newVsyncEventData();
        if (data == null) {
            return null;
        }
        if (sNativeEngineAttached) {
            try {
                long[] buf = new long[PULSE_BUF_LEN];
                NativeBridge.nativeVsyncQueryLatest(buf);
                long off = sClockOffsetNs;
                populateVsyncEventData(
                        data,
                        buf[2],            // vsyncId
                        buf[4],            // frameIntervalNs
                        buf[5] + off,      // deadlineNs
                        buf[6] + off);     // expectedPresentationNs
                return data;
            } catch (Throwable ignored) {
                // Fall back to pure-Java timeline below.
            }
        }
        long now = currentVsyncTimeNanos();
        long vsyncId;
        long deadline;
        long presentation;
        synchronized (LOCK) {
            if (sFbEpochNs == 0L) sFbEpochNs = now;
            long slot = fallbackFloorSlotLocked(now);
            deadline = sFbEpochNs + (slot + 1L) * FRAME_INTERVAL_NS;
            if (deadline <= now) {
                slot++;
                deadline = sFbEpochNs + (slot + 1L) * FRAME_INTERVAL_NS;
            }
            presentation = sFbEpochNs + (slot + 2L) * FRAME_INTERVAL_NS;
            vsyncId = sFbVsyncIdSeq++;
        }
        populateVsyncEventData(data, vsyncId, FRAME_INTERVAL_NS, deadline, presentation);
        return data;
    }

    /**
     * Deterministically delivers any pending VSYNC immediately on the calling (main Looper) thread
     * instead of waiting for the next VSYNC deadline. Used by wait-idle, advance-clock, and
     * synchronous control gestures. Invalidates any outstanding timer arm so no stale wake fires.
     */
    public static boolean pumpPendingVsync() {
        final List<ReceiverEntry> due;
        final long[] pulse = sMainPulseBuf;
        synchronized (LOCK) {
            due = snapshotAndClearPendingLocked();
            if (due.isEmpty()) {
                cancelTimerLocked();
                return false;
            }
            if (sNativeEngineAttached) {
                try {
                    NativeBridge.nativeVsyncConsumePump(pulse);
                } catch (Throwable ignored) {
                    fillFallbackPumpPulseLocked(pulse);
                }
            } else {
                cancelFallbackTimerLocked();
                fillFallbackPumpPulseLocked(pulse);
            }
        }
        return deliverToSnapshot(due, pulse, /*pumpedSync=*/true);
    }

    // ---- Internal delivery & timer management ----

    private static final Object FALLBACK_MSG_TOKEN = new Object();

    private static void onNativeWakeFdReadable() {
        final long[] pulse = sMainPulseBuf;
        final List<ReceiverEntry> due;
        synchronized (LOCK) {
            if (sShutdown || !sNativeEngineAttached) {
                return;
            }
            boolean hasPulse;
            try {
                hasPulse = NativeBridge.nativeVsyncConsumeDue(pulse);
            } catch (Throwable t) {
                ArtletBootstrap.reportUncaughtError("vsync-fd", t);
                return;
            }
            if (!hasPulse) {
                return;
            }
            due = snapshotAndClearPendingLocked();
            if (due.isEmpty()) {
                cancelTimerLocked();
                return;
            }
        }
        deliverToSnapshot(due, pulse, /*pumpedSync=*/false);
    }

    private static List<ReceiverEntry> snapshotAndClearPendingLocked() {
        List<ReceiverEntry> out = new ArrayList<>(4);
        if (sShutdown) {
            return out;
        }
        Iterator<Map.Entry<Long, ReceiverEntry>> it = sReceivers.entrySet().iterator();
        while (it.hasNext()) {
            ReceiverEntry entry = it.next().getValue();
            if (entry.disposed) {
                it.remove();
                continue;
            }
            Object receiver = entry.receiverRef != null ? entry.receiverRef.get() : null;
            if (receiver == null) {
                entry.disposed = true;
                entry.pending = false;
                it.remove();
                continue;
            }
            if (entry.pending) {
                entry.pending = false;
                out.add(entry);
            }
        }
        return out;
    }

    private static boolean deliverToSnapshot(List<ReceiverEntry> due, long[] pulse, boolean pumpedSync) {
        ensureReflection();
        if (sOnVsyncMethod == null || due.isEmpty()) {
            return false;
        }

        final long generation = pulse[0];
        final long slot = pulse[1];
        final long vsyncId = pulse[2];
        final long off = sClockOffsetNs;
        final long intendedNs = pulse[3] + off;
        final long frameIntervalNs = pulse[4] > 0L ? pulse[4] : FRAME_INTERVAL_NS;
        final long deadlineNs = pulse[5] + off;
        final long presentationNs = pulse[6] + off;
        final long requestNs = pulse[7];
        final long missedSlots = pulse[8];
        final long wakeNs = pulse[9];
        final int sourceKind = (int) pulse[10];

        final long dispatchNs = System.nanoTime();

        sActiveVsyncId = vsyncId;
        sActiveIntendedVsyncNs = intendedNs;
        sActiveDeadlineNs = deadlineNs;
        sActivePresentationNs = presentationNs;
        sActiveFrameIntervalNs = frameIntervalNs;
        if (sControlledClock) {
            sActiveDispatchCause = NativeBridge.FRAME_CAUSE_CONTROLLED_PUMP;
        } else if (pumpedSync) {
            sActiveDispatchCause = NativeBridge.FRAME_CAUSE_CTL_GESTURE_PUMP;
        } else {
            sActiveDispatchCause = NativeBridge.FRAME_CAUSE_REALTIME_VSYNC;
        }

        int deliveredReceivers = 0;
        for (int i = 0; i < due.size(); i++) {
            ReceiverEntry entry = due.get(i);
            Object receiver = entry.receiverRef != null ? entry.receiverRef.get() : null;
            if (receiver == null) {
                disposeReceiver(entry.handle);
                continue;
            }
            Object vsyncData = (entry.vsyncDataRef != null) ? entry.vsyncDataRef.get() : null;
            if (vsyncData == null) {
                vsyncData = newVsyncEventData();
            }
            if (vsyncData != null) {
                populateVsyncEventData(vsyncData, vsyncId, frameIntervalNs, deadlineNs, presentationNs);
            }
            int frame = ++entry.frameCounter;
            entry.lastRealtimeNs = pumpedSync ? 0L : intendedNs;
            try {
                sDeliveredCount.incrementAndGet();
                deliveredReceivers++;
                sOnVsyncMethod.invoke(receiver, intendedNs, 0L, frame, vsyncData);
            } catch (Throwable t) {
                System.err.println("[Artlet][Vsync] Error invoking DisplayEventReceiver.onVsync: " + t);
                t.printStackTrace(System.err);
            }
        }
        if (deliveredReceivers > 0) {
            Handler h = sMainHandler;
            if (h != null && !sShutdown) {
                sInFlightChoreographerFrames.incrementAndGet();
                if (!h.post(sCompleteInFlightFrameRunnable)) {
                    sCompleteInFlightFrameRunnable.run();
                }
            }
        }

        if (sDiagEnabled && deliveredReceivers > 0) {
            int flags = pumpedSync ? NativeBridge.VSYNC_FLAG_PUMPED_SYNC : 0;
            int src = sourceKind > 0 ? sourceKind
                    : (sControlledClock ? NativeBridge.VSYNC_SOURCE_CONTROLLED
                                        : NativeBridge.VSYNC_SOURCE_SOFTWARE);
            try {
                NativeBridge.nativeRecordVsyncEvent(
                        generation,
                        slot,
                        vsyncId,
                        requestNs,
                        pumpedSync ? 0L : pulse[3],  // scheduledNs in native clock domain
                        wakeNs,
                        dispatchNs - off,            // dispatchNs in native clock domain
                        missedSlots,
                        deliveredReceivers,
                        src,
                        flags);
            } catch (Throwable ignored) {
                // Standalone Java tests without NativeBridge.
            }
        }

        // If any receiver scheduled the next VSYNC during delivery, ensure the timer is armed.
        synchronized (LOCK) {
            if (!sShutdown && !sControlledClock && !sPaused && hasAnyPendingLocked()) {
                armTimerLocked();
            }
        }
        return deliveredReceivers > 0;
    }

    private static boolean hasAnyPendingLocked() {
        for (ReceiverEntry entry : sReceivers.values()) {
            if (!entry.disposed && entry.pending && entry.receiverRef != null && entry.receiverRef.get() != null) {
                return true;
            }
        }
        return false;
    }

    // Caller must hold LOCK. Lock ordering is strictly LOCK -> HostVsyncEngine::mu_ (or Handler queue),
    // preventing disposeReceiver/pumpPendingVsync from cancelling a concurrently scheduled timer arm.
    private static void armTimerLocked() {
        if (sNativeEngineAttached) {
            try {
                NativeBridge.nativeVsyncSchedule();
                return;
            } catch (Throwable ignored) {
                // Fall back to pure-Java timer.
            }
        }
        armFallbackTimerLocked();
    }

    private static void cancelTimerLocked() {
        if (sNativeEngineAttached) {
            try {
                NativeBridge.nativeVsyncCancel();
            } catch (Throwable ignored) {
                // Standalone probe.
            }
        } else {
            cancelFallbackTimerLocked();
        }
    }

    private static void attachNativeFdLocked(Looper mainLooper, boolean controlled) {
        if (mainLooper == null) {
            return;
        }
        int fd = -1;
        try {
            fd = NativeBridge.nativeVsyncInit(controlled);
        } catch (Throwable ignored) {
            // Standalone Java test without NativeBridge.
            return;
        }
        if (fd < 0) {
            return;
        }
        try {
            FileDescriptor fdObj = wrapRawFd(fd);
            MessageQueue queue = mainLooper.getQueue();
            queue.addOnFileDescriptorEventListener(
                    fdObj,
                    MessageQueue.OnFileDescriptorEventListener.EVENT_INPUT,
                    (f, events) -> {
                        if (sShutdown) {
                            return 0;
                        }
                        onNativeWakeFdReadable();
                        return sShutdown ? 0 : MessageQueue.OnFileDescriptorEventListener.EVENT_INPUT;
                    });
            synchronized (LOCK) {
                sWakeFdObj = fdObj;
                sWakeQueue = queue;
                sNativeEngineAttached = true;
                if (!controlled && !sShutdown) attachVulkanWakeFd(queue);
                if (!sShutdown && !sControlledClock && !sPaused && hasAnyPendingLocked()) {
                    armTimerLocked();
                }
            }
        } catch (Throwable t) {
            System.err.println("[Artlet][Vsync] MessageQueue FD listener unavailable, using async Handler fallback: " + t);
            try {
                NativeBridge.nativeVsyncShutdown();
            } catch (Throwable ignored) {
                // Best-effort cleanup.
            }
        }
    }

    private static void attachVulkanWakeFd(MessageQueue queue) {
        int fd = -1;
        FileDescriptor wake = null;
        try {
            fd = NativeBridge.nativeVulkanWakeFd(true);
            if (fd < 0) return;
            wake = wrapRawFd(fd);
            queue.addOnFileDescriptorEventListener(wake,
                    MessageQueue.OnFileDescriptorEventListener.EVENT_INPUT, (f, events) -> {
                        if (sShutdown) return 0;
                        long root = NativeBridge.nativeConsumeVulkanFrame();
                        if (root >= 0) scheduleVulkanFrame(root);
                        return MessageQueue.OnFileDescriptorEventListener.EVENT_INPUT;
                    });
            sVulkanWakeFd = wake;
        } catch (Exception | LinkageError e) {
            // Older CLIs and Loopers without FD support use the JNI callback.
            if (wake != null) clearRawFd(wake);
            if (fd >= 0) NativeBridge.nativeVulkanWakeFd(false);
        }
    }

    private static void scheduleVulkanFrame(long root) {
        // The render Looper may already have received this pulse while the
        // main Looper was waiting for the GPU. Let a newly requested traversal
        // join it only if it ran on the preceding pulse and has most of this
        // period left. Never advance another receiver or deliver a pulse twice.
        sSchedulingVulkan = true;
        ReceiverEntry entry;
        try {
            HostViewRoot.onVulkanFrame(root);
        } finally {
            sSchedulingVulkan = false;
            entry = sVulkanReceiver;
            sVulkanReceiver = null;
        }
        if (entry == null || sActiveDispatchCause != NativeBridge.FRAME_CAUSE_REALTIME_VSYNC ||
                sMainPulseBuf[2] != sActiveVsyncId || entry.lastRealtimeNs == 0L ||
                Math.abs(sActiveIntendedVsyncNs - entry.lastRealtimeNs - sActiveFrameIntervalNs) > 1L) {
            return;
        }
        long age = System.nanoTime() - sActiveIntendedVsyncNs;
        if (age < 0L || age > sActiveFrameIntervalNs / 4) return;
        synchronized (LOCK) {
            if (!entry.pending || entry.disposed || sShutdown || sControlledClock || sPaused) return;
            entry.pending = false;
            if (!hasAnyPendingLocked()) cancelTimerLocked();
        }
        deliverToSnapshot(Collections.singletonList(entry), sMainPulseBuf, false);
    }

    private static void calibrateClockOffset() {
        long bestSpan = Long.MAX_VALUE;
        long bestOffset = 0L;
        try {
            for (int i = 0; i < 5; i++) {
                long a = System.nanoTime();
                long nativeNs = NativeBridge.nativeMonotonicNs();
                long b = System.nanoTime();
                long span = b - a;
                if (span >= 0L && span < bestSpan) {
                    bestSpan = span;
                    long mid = a + (span / 2L);
                    bestOffset = mid - nativeNs;
                }
            }
        } catch (Throwable ignored) {
            sClockOffsetNs = 0L;
            return;
        }
        // When Java System.nanoTime() and C++ CLOCK_MONOTONIC agree (within 1ms), use exact zero
        // offset so we never inject measurement jitter into an aligned clock domain.
        sClockOffsetNs = (Math.abs(bestOffset) <= 1_000_000L) ? 0L : bestOffset;
    }

    private static Handler createAsyncHandler(Looper looper, Handler fallback) {
        if (looper == null) return fallback;
        try {
            return Handler.createAsync(looper);
        } catch (Throwable ignored) {
            return fallback != null ? fallback : new Handler(looper);
        }
    }

    private static FileDescriptor wrapRawFd(int fd) throws Exception {
        FileDescriptor fdo = new FileDescriptor();
        try {
            Method setInt = FileDescriptor.class.getMethod("setInt$", int.class);
            setInt.invoke(fdo, fd);
            return fdo;
        } catch (Throwable ignored) {
            Field f = FileDescriptor.class.getDeclaredField("descriptor");
            f.setAccessible(true);
            f.setInt(fdo, fd);
            return fdo;
        }
    }

    private static void clearRawFd(FileDescriptor fdo) {
        if (fdo == null) return;
        try {
            Method setInt = FileDescriptor.class.getMethod("setInt$", int.class);
            setInt.invoke(fdo, -1);
            return;
        } catch (Throwable ignored) {
            // Fall through to direct field clear.
        }
        try {
            Field f = FileDescriptor.class.getDeclaredField("descriptor");
            f.setAccessible(true);
            f.setInt(fdo, -1);
        } catch (Throwable ignored) {
            // Best-effort clear.
        }
    }

    // ---- Pure-Java absolute timeline fallback (for standalone Java tests without NativeBridge) ----

    private static void resetFallbackTimelineLocked() {
        sFbEpochNs = 0L;
        sFbLastDeliveredSlot = -1L;
        sFbLastDeliveredTsNs = 0L;
        sFbArmed = false;
        sFbArmedTargetSlot = -1L;
        sFbArmedTargetNs = 0L;
        sFbFirstRequestNs = 0L;
        sFbArmGen++;
    }

    private static long fallbackFloorSlotLocked(long nowNs) {
        if (nowNs <= sFbEpochNs) return 0L;
        return (nowNs - sFbEpochNs) / FRAME_INTERVAL_NS;
    }

    private static void armFallbackTimerLocked() {
        if (sShutdown || sControlledClock || sPaused || sFbArmed) {
            return;
        }
        final Handler h = sAsyncHandler != null ? sAsyncHandler : resolveHandlerLocked();
        if (h == null) return;
        long nowNs = System.nanoTime();
        if (sFbEpochNs == 0L) {
            sFbEpochNs = nowNs;
            sFbLastDeliveredSlot = 0L;
        }
        long targetSlot = Math.max(sFbLastDeliveredSlot + 1L, fallbackFloorSlotLocked(nowNs) + 1L);
        long targetNs = sFbEpochNs + targetSlot * FRAME_INTERVAL_NS;
        while (targetNs <= sFbLastDeliveredTsNs || targetNs <= nowNs) {
            targetSlot++;
            targetNs = sFbEpochNs + targetSlot * FRAME_INTERVAL_NS;
        }
        sFbArmed = true;
        sFbArmedTargetSlot = targetSlot;
        sFbArmedTargetNs = targetNs;
        sFbFirstRequestNs = nowNs;
        final long gen = ++sFbArmGen;
        long remNs = targetNs - nowNs;
        long delayMs = Math.max(0L, (remNs + 500_000L) / 1_000_000L);
        h.postAtTime(() -> onFallbackTimerFire(gen), FALLBACK_MSG_TOKEN, SystemClock.uptimeMillis() + delayMs);
    }

    private static void cancelFallbackTimerLocked() {
        sFbArmed = false;
        sFbArmGen++;
        Handler h = sAsyncHandler != null ? sAsyncHandler : sMainHandler;
        if (h != null) {
            h.removeCallbacksAndMessages(FALLBACK_MSG_TOKEN);
        }
    }

    private static void onFallbackTimerFire(long gen) {
        final long[] pulse = sMainPulseBuf;
        final List<ReceiverEntry> due;
        synchronized (LOCK) {
            if (sShutdown || sControlledClock || sPaused || !sFbArmed || sFbArmGen != gen) {
                return;
            }
            long nowNs = System.nanoTime();
            long dueSlot = fallbackFloorSlotLocked(nowNs);
            if (dueSlot < sFbArmedTargetSlot) {
                long remNs = sFbArmedTargetNs - nowNs;
                long delayMs = Math.max(1L, (remNs + 500_000L) / 1_000_000L);
                Handler h = sAsyncHandler != null ? sAsyncHandler : resolveHandlerLocked();
                if (h != null) {
                    h.postAtTime(() -> onFallbackTimerFire(gen), FALLBACK_MSG_TOKEN,
                            SystemClock.uptimeMillis() + delayMs);
                }
                return;
            }
            long intendedNs = sFbEpochNs + dueSlot * FRAME_INTERVAL_NS;
            long missed = Math.max(0L, dueSlot - sFbArmedTargetSlot);
            sFbArmed = false;
            sFbLastDeliveredSlot = dueSlot;
            sFbLastDeliveredTsNs = Math.max(intendedNs, sFbLastDeliveredTsNs + 1L);
            pulse[0] = 1L;
            pulse[1] = dueSlot;
            pulse[2] = sFbVsyncIdSeq++;
            pulse[3] = sFbLastDeliveredTsNs;
            pulse[4] = FRAME_INTERVAL_NS;
            pulse[5] = sFbEpochNs + (dueSlot + 1L) * FRAME_INTERVAL_NS;
            pulse[6] = sFbEpochNs + (dueSlot + 2L) * FRAME_INTERVAL_NS;
            pulse[7] = sFbFirstRequestNs;
            pulse[8] = missed;
            pulse[9] = nowNs;
            pulse[10] = NativeBridge.VSYNC_SOURCE_SOFTWARE;
            due = snapshotAndClearPendingLocked();
        }
        if (!due.isEmpty()) {
            deliverToSnapshot(due, pulse, /*pumpedSync=*/false);
        }
    }

    private static void fillFallbackPumpPulseLocked(long[] pulse) {
        long nowNs = System.nanoTime();
        if (sFbEpochNs == 0L) sFbEpochNs = nowNs;
        long ts = Math.max(nowNs, sFbLastDeliveredTsNs + 1L);
        long slot = Math.max(sFbLastDeliveredSlot, fallbackFloorSlotLocked(ts));
        sFbLastDeliveredSlot = slot;
        sFbLastDeliveredTsNs = ts;
        pulse[0] = 1L;
        pulse[1] = slot;
        pulse[2] = sFbVsyncIdSeq++;
        pulse[3] = ts;
        pulse[4] = FRAME_INTERVAL_NS;
        pulse[5] = ts + FRAME_INTERVAL_NS;
        pulse[6] = ts + (FRAME_INTERVAL_NS * 2L);
        pulse[7] = nowNs;
        pulse[8] = 0L;
        pulse[9] = 0L;
        pulse[10] = sControlledClock ? NativeBridge.VSYNC_SOURCE_CONTROLLED : NativeBridge.VSYNC_SOURCE_SOFTWARE;
    }

    private static Handler resolveHandlerLocked() {
        if (sMainHandler != null) return sMainHandler;
        Looper main = Looper.getMainLooper();
        if (main != null) {
            sMainLooper = main;
            sMainHandler = new Handler(main);
            sAsyncHandler = createAsyncHandler(main, sMainHandler);
            return sMainHandler;
        }
        return null;
    }

    private static synchronized void ensureReflection() {
        if (sReflectInit) return;
        sReflectInit = true;
        try {
            sDerClass = Class.forName("android.view.DisplayEventReceiver");
            sVsyncDataClass = Class.forName("android.view.DisplayEventReceiver$VsyncEventData");
            sVsyncDataCtor = sVsyncDataClass.getDeclaredConstructor();
            sVsyncDataCtor.setAccessible(true);

            sFrameIntervalField = sVsyncDataClass.getField("frameInterval");
            sFrameTimelinesField = sVsyncDataClass.getField("frameTimelines");
            sFrameTimelinesLenField = sVsyncDataClass.getField("frameTimelinesLength");
            sPreferredIdxField = sVsyncDataClass.getField("preferredFrameTimelineIndex");

            Class<?> tlCls = Class.forName("android.view.DisplayEventReceiver$VsyncEventData$FrameTimeline");
            sTimelineVsyncIdField = tlCls.getField("vsyncId");
            sTimelineDeadlineField = tlCls.getField("deadline");
            sTimelinePresentationField = tlCls.getField("expectedPresentationTime");

            sOnVsyncMethod = sDerClass.getMethod(
                    "onVsync", long.class, long.class, int.class, sVsyncDataClass);
            sOnVsyncMethod.setAccessible(true);
        } catch (Throwable t) {
            System.err.println("[Artlet][Vsync] Reflection setup warning: " + t);
        }
    }

    private static Object newVsyncEventData() {
        if (sVsyncDataCtor == null) return null;
        try {
            return sVsyncDataCtor.newInstance();
        } catch (Throwable t) {
            return null;
        }
    }

    private static void populateVsyncEventData(Object vsyncData,
                                               long vsyncId,
                                               long frameIntervalNs,
                                               long deadlineNs,
                                               long presentationNs) {
        try {
            sFrameIntervalField.setLong(vsyncData, frameIntervalNs);
            sFrameTimelinesLenField.setInt(vsyncData, 1);
            sPreferredIdxField.setInt(vsyncData, 0);
            Object[] timelines = (Object[]) sFrameTimelinesField.get(vsyncData);
            if (timelines != null && timelines.length > 0 && timelines[0] != null) {
                sTimelineVsyncIdField.setLong(timelines[0], vsyncId);
                sTimelineDeadlineField.setLong(timelines[0], deadlineNs);
                sTimelinePresentationField.setLong(timelines[0], presentationNs);
            }
        } catch (Throwable ignored) {
            // Keep default placeholder fields on unexpected framework changes.
        }
    }
}
