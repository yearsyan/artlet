package dev.artlet.window;

import android.content.Context;
import android.graphics.Color;
import android.graphics.HardwareRenderer;
import android.graphics.RecordingCanvas;
import android.graphics.Rect;
import android.graphics.RenderNode;
import android.util.DisplayMetrics;
import android.view.Surface;
import android.view.View;
import android.view.ViewGroup;

import dev.artlet.bootstrap.NativeBridge;

import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.function.Supplier;

/**
 * Hardware-accelerated window renderer backed by Android 17's real android.view.ThreadedRenderer,
 * RenderNode display lists, RecordingCanvas, and Artlet's 3-slot ANativeWindow Ganesh GLES
 * pipeline. Commits RGBA frames directly inside C++ without Java pixel array round-trips.
 */
public final class HostHardwareRenderer implements HostRenderer {
    // Mirrors android.view.View private flags verified on Android 17.
    private static final int VIEW_PFLAG_DRAWN = 0x00000020;
    private static final int VIEW_PFLAG_INVALIDATED = 0x80000000;
    private static final long FRAME_INTERVAL_NS = 16_666_667L;
    private static final int MAX_SUBMIT_ATTEMPTS = 3;

    // All windows submit on the same UI thread. Count only its synchronous HWUI waits,
    // including a submission still in progress when the control thread checks its deadline.
    private static final Object sSyncLock = new Object();
    private static long sSyncTotalNs;
    private static long sSyncStartNs;

    public static long getSyncTimeNanos() {
        synchronized (sSyncLock) {
            return sSyncTotalNs + (sSyncStartNs == 0 ? 0 : System.nanoTime() - sSyncStartNs);
        }
    }

    private static int syncAndDraw(HardwareRenderer.FrameRenderRequest request) {
        synchronized (sSyncLock) {
            sSyncStartNs = System.nanoTime();
        }
        try {
            return request.syncAndDraw();
        } finally {
            synchronized (sSyncLock) {
                sSyncTotalNs += System.nanoTime() - sSyncStartNs;
                sSyncStartNs = 0;
            }
        }
    }

    // Cached required API 37 reflection handles (fail loudly on drift).
    private static volatile boolean sReflectReady = false;
    private static Class<?> sThreadedRendererCls;
    private static Method sTrCreate;
    private static Method sTrInitialize;
    private static Method sTrSetup;
    private static Method sTrDestroyHardwareResources;
    private static Field sTrLightZ;
    private static Field sTrLightRadius;
    private static Field sTrNextRtFrameCallbacks;

    private static Method sHrSetRtAnimationsEnabledForWindow;
    private static Method sHrForceDrawNextFrame;
    private static Method sHrSetStopped;
    private static Method sHrSetFrameCallback;
    private static Method sHrRemoveObserver;
    private static Method sFrrSetFrameInfo;

    private static Class<?> sFrameInfoCls;
    private static Constructor<?> sFrameInfoCtor;
    private static Method sFrameInfoSetVsync;
    private static Field sFrameInfoArray;

    private static Field sAttachRootView;
    private static Field sAttachHwAccel;
    private static Field sAttachHwAccelReq;
    private static Field sAttachThreadedRenderer;
    private static Field sAttachDrawingTime;

    private static Field sViewPrivateFlags;
    private static Field sViewRecreateDisplayList;
    private static Field sViewFrameMetricsObservers;
    private static Field sViewRenderNode;
    private static Field sViewBackgroundRenderNode;
    private static Method sViewUpdateDisplayListIfDirty;
    private static Method sViewDestroyHardwareResources;
    private static Method sFmoGetRendererObserver;
    private static Method sRnEndAllAnimators;
    private static Method sRnForceEndAnimators;

    // Indices matching android.graphics.FrameInfo (API 37).
    private static final int FI_HANDLE_INPUT_START = 5;
    private static final int FI_ANIMATION_START = 6;
    private static final int FI_PERFORM_TRAVERSALS_START = 7;
    private static final int FI_DRAW_START = 8;

    private final Context mContext;
    private int mWidth;
    private int mHeight;
    private float mDensity;
    private final Surface mSurface;
    private final long mSurfaceId;
    private final HardwareRenderer mThreadedRenderer;
    private final RenderNode mSceneRoot;
    private final Object mFrameInfo;
    private final Map<Long, HostChildLayer.CachedBitmap> mChildBitmaps = new HashMap<>();

    private volatile boolean mActive = true;
    private volatile boolean mReleased = false;
    private boolean mRedrawRequested = false;

    public HostHardwareRenderer(Context context, String name, int width, int height) {
        ensureReflection();
        mContext = context;
        mWidth = Math.max(1, width);
        mHeight = Math.max(1, height);
        DisplayMetrics dm = context != null && context.getResources() != null
                ? context.getResources().getDisplayMetrics()
                : null;
        mDensity = (dm != null && dm.density > 0f) ? dm.density : 2.0f;

        long[] idOut = new long[1];
        Surface surf = NativeBridge.nativeCreateGpuSurface(mWidth, mHeight, idOut);
        if (surf == null || idOut[0] <= 0L || !surf.isValid()) {
            if (surf != null) {
                try {
                    surf.release();
                } catch (Throwable ignored) {
                    // Best-effort cleanup.
                }
            }
            if (idOut[0] > 0L) {
                NativeBridge.nativeDestroyGpuSurface(idOut[0]);
            }
            throw new IllegalStateException("Failed to create Artlet GPU HostSurface (" + mWidth + "x" + mHeight + ")");
        }

        HardwareRenderer tr = null;
        try {
            Object rawTr = sTrCreate.invoke(null, context, Boolean.FALSE,
                    name != null && !name.isEmpty() ? name : "ArtletWindow");
            if (!(rawTr instanceof HardwareRenderer)) {
                throw new IllegalStateException("ThreadedRenderer.create returned " + rawTr);
            }
            tr = (HardwareRenderer) rawTr;
            // Route RenderNode animations (ripples, ViewPropertyAnimator, AVD) through UI-driven
            // SYNC_REDRAW_REQUESTED so the main Looper stays the sole frame submission owner.
            sHrSetRtAnimationsEnabledForWindow.invoke(tr, Boolean.FALSE);
            tr.setOpaque(true);
            sTrInitialize.invoke(tr, surf);

            RenderNode sceneRoot = new RenderNode("ArtletScene");
            sceneRoot.setPosition(0, 0, mWidth, mHeight);
            sceneRoot.setClipToBounds(true);
            tr.setContentRoot(sceneRoot);

            mSurface = surf;
            mSurfaceId = idOut[0];
            mThreadedRenderer = tr;
            mSceneRoot = sceneRoot;
            mFrameInfo = sFrameInfoCtor.newInstance();
        } catch (Throwable t) {
            if (tr != null) {
                try {
                    tr.setSurface(null);
                    tr.destroy();
                } catch (Throwable ignored) {
                    // Best-effort rollback.
                }
            }
            try {
                surf.release();
            } catch (Throwable ignored) {
                // Best-effort rollback.
            }
            NativeBridge.nativeDestroyGpuSurface(idOut[0]);
            Throwable cause = (t instanceof InvocationTargetException && t.getCause() != null)
                    ? t.getCause()
                    : t;
            throw new IllegalStateException("Failed to initialize HostHardwareRenderer: " + cause, cause);
        }
    }

    @Override
    public String name() {
        return "gpu";
    }

    @Override
    public boolean isHardwareAccelerated() {
        return true;
    }

    @Override
    public Surface getSurface() {
        return mSurface;
    }

    @Override
    public long getSurfaceId() {
        return mSurfaceId;
    }

    @Override
    public int getWidth() {
        return mWidth;
    }

    @Override
    public int getHeight() {
        return mHeight;
    }

    @Override
    public boolean isValid() {
        return !mReleased && mSurface.isValid();
    }

    @Override
    public void configureAttachInfo(Object attachInfo, View rootView) {
        if (attachInfo == null) {
            throw new IllegalStateException("HostHardwareRenderer requires non-null View$AttachInfo");
        }
        try {
            sAttachRootView.set(attachInfo, rootView);
            sAttachHwAccel.setBoolean(attachInfo, true);
            sAttachHwAccelReq.setBoolean(attachInfo, true);
            sAttachThreadedRenderer.set(attachInfo, mThreadedRenderer);
        } catch (IllegalAccessException e) {
            throw new IllegalStateException("Failed to configure hardware View$AttachInfo", e);
        }
    }

    @Override
    public void setupForRoot(Object attachInfo) {
        if (mReleased || attachInfo == null) return;
        try {
            sTrSetup.invoke(mThreadedRenderer, mWidth, mHeight, attachInfo, null);
            // Fall back to standard Material lighting defaults if theme attributes were unset.
            float lightZ = sTrLightZ != null ? sTrLightZ.getFloat(mThreadedRenderer) : 0f;
            float lightRadius = sTrLightRadius != null ? sTrLightRadius.getFloat(mThreadedRenderer) : 0f;
            if (lightZ <= 1f || lightRadius <= 1f) {
                mThreadedRenderer.setLightSourceGeometry(
                        mWidth * 0.5f, 0f, 600f * mDensity, 800f * mDensity);
                mThreadedRenderer.setLightSourceAlpha(0.039f, 0.19f);
            }
        } catch (Throwable t) {
            Throwable cause = (t instanceof InvocationTargetException && t.getCause() != null)
                    ? t.getCause()
                    : t;
            throw new IllegalStateException("ThreadedRenderer.setup failed: " + cause, cause);
        }
    }

    @Override
    public boolean resize(int width, int height, Object attachInfo) {
        if (mReleased || !mSurface.isValid()) {
            return false;
        }
        int newW = Math.max(1, width);
        int newH = Math.max(1, height);
        DisplayMetrics dm = mContext != null && mContext.getResources() != null
                ? mContext.getResources().getDisplayMetrics()
                : null;
        if (dm != null && dm.density > 0f) {
            mDensity = dm.density;
        }
        if (newW == mWidth && newH == mHeight) {
            if (attachInfo != null) {
                setupForRoot(attachInfo);
            }
            return true;
        }
        if (!NativeBridge.nativeResizeGpuSurface(mSurfaceId, newW, newH)) {
            return false;
        }
        mWidth = newW;
        mHeight = newH;
        mSceneRoot.setPosition(0, 0, mWidth, mHeight);
        mSceneRoot.setClipToBounds(true);
        if (attachInfo != null) {
            setupForRoot(attachInfo);
        }
        return true;
    }

    @Override
    public void setActive(boolean active) {
        if (mReleased) return;
        mActive = active;
        mRedrawRequested = false;
        try {
            if (active) {
                mThreadedRenderer.setContentRoot(mSceneRoot);
            }
            sHrSetStopped.invoke(mThreadedRenderer, !active);
        } catch (Throwable ignored) {
            // Best-effort renderer pause/resume.
        }
    }

    @Override
    public void destroyWindowHardwareResources(View decorView) {
        if (mReleased || decorView == null) return;
        endSubtreeRenderNodeAnimators(decorView);
        try {
            sTrDestroyHardwareResources.invoke(mThreadedRenderer, decorView);
        } catch (Throwable ignored) {
            // Best-effort hardware resource teardown on window hide (matching ViewRootImpl).
        }
    }

    private static void endSubtreeRenderNodeAnimators(View view) {
        if (view == null) return;
        endNodeAnimators(sViewRenderNode, view);
        endNodeAnimators(sViewBackgroundRenderNode, view);
        if (view instanceof ViewGroup) {
            ViewGroup vg = (ViewGroup) view;
            for (int i = 0; i < vg.getChildCount(); i++) {
                endSubtreeRenderNodeAnimators(vg.getChildAt(i));
            }
        }
    }

    private static void endNodeAnimators(Field field, View view) {
        if (field == null) return;
        try {
            Object rn = field.get(view);
            if (rn != null) {
                if (sRnEndAllAnimators != null) sRnEndAllAnimators.invoke(rn);
                if (sRnForceEndAnimators != null) sRnForceEndAnimators.invoke(rn);
            }
        } catch (Throwable ignored) {
            // Best-effort cancellation of orphaned RenderNodeAnimators (e.g. RippleAnimationSession loop).
        }
    }

    @Override
    public boolean hasPendingRedraw() {
        return mActive && !mReleased && mRedrawRequested;
    }

    @Override
    @SuppressWarnings("unchecked")
    public void unregisterFrameMetricsObservers(View rootView) {
        if (mReleased || rootView == null || sViewFrameMetricsObservers == null
                || sHrRemoveObserver == null || sFmoGetRendererObserver == null) {
            return;
        }
        try {
            Object raw = sViewFrameMetricsObservers.get(rootView);
            if (raw instanceof List<?>) {
                List<?> observers = (List<?>) raw;
                for (Object fmo : observers) {
                    if (fmo == null) continue;
                    Object hro = sFmoGetRendererObserver.invoke(fmo);
                    if (hro != null) {
                        sHrRemoveObserver.invoke(mThreadedRenderer, hro);
                    }
                }
            }
        } catch (Throwable ignored) {
            // Best-effort observer cleanup on overlay detach.
        }
        if (rootView instanceof ViewGroup) {
            ViewGroup vg = (ViewGroup) rootView;
            for (int i = 0; i < vg.getChildCount(); i++) {
                unregisterFrameMetricsObservers(vg.getChildAt(i));
            }
        }
    }

    @Override
    public void destroySubtreeResources(View rootView) {
        if (rootView == null) return;
        try {
            // Destroy only the overlay View subtree's hardware resources without calling
            // ThreadedRenderer.destroyHardwareResources() (which calls clearContent() on the shared root).
            sViewDestroyHardwareResources.invoke(rootView);
        } catch (Throwable ignored) {
            // Best-effort cleanup for overlay removal.
        }
    }

    @Override
    public DrawResult drawAndCommit(HostWindowScene scene,
                                    long drawingTimeMs,
                                    long traversalStartNs,
                                    FrameTimingInfo frameTiming,
                                    long rootGeneration,
                                    long inputSeq,
                                    boolean forceRender,
                                    Supplier<String> treeJsonSupplier) {
        if (!mActive || mReleased) {
            return DrawResult.INACTIVE;
        }
        if (!mSurface.isValid()) {
            NativeBridge.nativeRecordGpuEvent(NativeBridge.GPU_EVENT_COMMIT_FAILURE);
            return DrawResult.FAILED;
        }
        mRedrawRequested = false;

        try {
            long drawStartNs = System.nanoTime();
            long frameStartNs = (traversalStartNs > 0L && traversalStartNs <= drawStartNs)
                    ? traversalStartNs
                    : drawStartNs;

            for (HostWindowScene.Layer layer : scene.layers) {
                if (layer.attachInfo != null) {
                    sAttachDrawingTime.setLong(layer.attachInfo, drawingTimeMs);
                }
                if (layer.renderer instanceof HostSoftwareRenderer) {
                    layer.softwareContent = ((HostSoftwareRenderer) layer.renderer)
                            .drawForHardwareScene(layer.view, scene.reuseSoftwareContent);
                } else {
                    layer.node = updateViewTreeDisplayList(layer.view);
                }
            }
            drainAndInstallRtFrameCallbacks(scene);

            mSceneRoot.setPosition(0, 0, mWidth, mHeight);
            mSceneRoot.setClipToBounds(true);
            RecordingCanvas canvas = mSceneRoot.beginRecording(mWidth, mHeight);
            try {
                canvas.drawColor(Color.WHITE);
                scene.draw(canvas, mChildBitmaps);
            } finally {
                mSceneRoot.endRecording();
            }

            String treeJson = treeJsonSupplier != null ? treeJsonSupplier.get() : "[]";
            boolean pendingSurfaceLossRecovery = false;

            for (int attempt = 0; attempt < MAX_SUBMIT_ATTEMPTS; attempt++) {
                if (!mActive || mReleased) {
                    return DrawResult.INACTIVE;
                }
                if (!mSurface.isValid()) {
                    NativeBridge.nativeRecordGpuEvent(NativeBridge.GPU_EVENT_COMMIT_FAILURE);
                    return DrawResult.FAILED;
                }
                // Bypass CanvasContext's 2ms AlreadyDrawn suppression so rapid headless CI
                // input/wait-idle cycles always produce a fresh GPU readback frame.
                sHrForceDrawNextFrame.invoke(mThreadedRenderer);

                long prevFrameNum = NativeBridge.nativeGetGpuSurfaceFrameNumber(mSurfaceId);
                final boolean useRealVsync =
                        (frameTiming != null && frameTiming.fromChoreographer && frameTiming.vsyncId > 0L);
                final long frameInterval = (frameTiming != null && frameTiming.frameIntervalNs > 0L)
                        ? frameTiming.frameIntervalNs
                        : HostVsyncScheduler.getFrameIntervalNs();
                final long intendedVsync = (useRealVsync && frameTiming.intendedVsyncNs > 0L)
                        ? frameTiming.intendedVsyncNs
                        : frameStartNs;
                final long vsyncId = useRealVsync ? frameTiming.vsyncId : -1L;
                final long deadline = (useRealVsync && frameTiming.deadlineNs > intendedVsync)
                        ? frameTiming.deadlineNs
                        : (intendedVsync + frameInterval);
                sFrameInfoSetVsync.invoke(
                        mFrameInfo, intendedVsync, frameStartNs, vsyncId, deadline,
                        frameStartNs, frameInterval, 0L, 0L);
                if (sFrameInfoArray != null) {
                    long[] fi = (long[]) sFrameInfoArray.get(mFrameInfo);
                    if (fi != null && fi.length > FI_DRAW_START) {
                        fi[FI_HANDLE_INPUT_START] = frameStartNs;
                        fi[FI_ANIMATION_START] = frameStartNs;
                        fi[FI_PERFORM_TRAVERSALS_START] = frameStartNs;
                        fi[FI_DRAW_START] = drawStartNs;
                    }
                }

                HardwareRenderer.FrameRenderRequest req =
                        mThreadedRenderer.createRenderRequest().setWaitForPresent(true);
                sFrrSetFrameInfo.invoke(req, mFrameInfo);
                int syncResult = syncAndDraw(req);

                if ((syncResult & HardwareRenderer.SYNC_CONTEXT_IS_STOPPED) != 0) {
                    if (!mActive || mReleased) {
                        return DrawResult.INACTIVE;
                    }
                    sHrSetStopped.invoke(mThreadedRenderer, Boolean.FALSE);
                    continue;
                }
                if ((syncResult & HardwareRenderer.SYNC_LOST_SURFACE_REWARD_IF_FOUND) != 0) {
                    if (!mSurface.isValid()) {
                        NativeBridge.nativeRecordGpuEvent(NativeBridge.GPU_EVENT_COMMIT_FAILURE);
                        return DrawResult.FAILED;
                    }
                    mThreadedRenderer.setSurface(mSurface);
                    pendingSurfaceLossRecovery = true;
                    continue;
                }
                if ((syncResult & HardwareRenderer.SYNC_FRAME_DROPPED) != 0) {
                    NativeBridge.nativeRecordGpuEvent(NativeBridge.GPU_EVENT_SYNC_DROPPED);
                    continue;
                }

                if ((syncResult & HardwareRenderer.SYNC_REDRAW_REQUESTED) != 0) {
                    mRedrawRequested = true;
                    NativeBridge.nativeRecordGpuEvent(NativeBridge.GPU_EVENT_REDRAW_REQUESTED);
                }

                if (NativeBridge.nativeCommitGpuFrame(
                        mSurfaceId, rootGeneration, prevFrameNum, treeJson, inputSeq)) {
                    if (pendingSurfaceLossRecovery) {
                        NativeBridge.nativeRecordGpuEvent(NativeBridge.GPU_EVENT_RECOVERED_SURFACE_LOSS);
                    }
                    return DrawResult.COMMITTED;
                }
            }

            NativeBridge.nativeRecordGpuEvent(NativeBridge.GPU_EVENT_COMMIT_FAILURE);
            return DrawResult.FAILED;
        } catch (Throwable t) {
            NativeBridge.nativeRecordGpuEvent(NativeBridge.GPU_EVENT_COMMIT_FAILURE);
            Throwable cause = (t instanceof InvocationTargetException && t.getCause() != null)
                    ? t.getCause()
                    : t;
            throw new IllegalStateException("HostHardwareRenderer drawAndCommit failed: " + cause, cause);
        }
    }

    @Override
    public void release(View decorView) {
        if (mReleased) return;
        mReleased = true;
        mActive = false;
        mRedrawRequested = false;
        HostChildLayer.clearCache(mChildBitmaps);
        try {
            if (decorView != null) {
                sTrDestroyHardwareResources.invoke(mThreadedRenderer, decorView);
            }
        } catch (Throwable ignored) {
            // Best-effort View hardware resource cleanup.
        }
        try {
            mThreadedRenderer.setSurface(null);
        } catch (Throwable ignored) {
            // Best-effort surface detach.
        }
        try {
            mThreadedRenderer.destroy();
        } catch (Throwable ignored) {
            // Best-effort RenderProxy teardown.
        }
        try {
            mSurface.release();
        } catch (Throwable ignored) {
            // Best-effort Java Surface release.
        }
        NativeBridge.nativeDestroyGpuSurface(mSurfaceId);
    }

    private RenderNode updateViewTreeDisplayList(View view) throws Exception {
        int flags = sViewPrivateFlags.getInt(view);
        flags |= VIEW_PFLAG_DRAWN;
        boolean recreate = (flags & VIEW_PFLAG_INVALIDATED) == VIEW_PFLAG_INVALIDATED;
        flags &= ~VIEW_PFLAG_INVALIDATED;
        sViewPrivateFlags.setInt(view, flags);
        sViewRecreateDisplayList.setBoolean(view, recreate);
        try {
            return (RenderNode) sViewUpdateDisplayListIfDirty.invoke(view);
        } finally {
            sViewRecreateDisplayList.setBoolean(view, false);
        }
    }

    @SuppressWarnings("unchecked")
    private void drainAndInstallRtFrameCallbacks(HostWindowScene scene) {
        if (sTrNextRtFrameCallbacks == null || sHrSetFrameCallback == null) return;
        try {
            // All visible roots submit their callbacks on the presenting ThreadedRenderer.
            ArrayList<Object> callbacks = null;
            for (HostWindowScene.Layer layer : scene.layers) {
                if (!(layer.renderer instanceof HostHardwareRenderer)) continue;
                HostHardwareRenderer owner = (HostHardwareRenderer) layer.renderer;
                ArrayList<Object> pending = (ArrayList<Object>) sTrNextRtFrameCallbacks.get(owner.mThreadedRenderer);
                if (pending == null || pending.isEmpty()) continue;
                sTrNextRtFrameCallbacks.set(owner.mThreadedRenderer, null);
                if (callbacks == null) callbacks = pending;
                else callbacks.addAll(pending);
            }
            if (callbacks == null) return;
            final ArrayList<Object> frameCallbacks = callbacks;
            Class<?> cbIface = Class.forName("android.graphics.HardwareRenderer$FrameDrawingCallback");
            Class<?> commitIface = Class.forName("android.graphics.HardwareRenderer$FrameCommitCallback");
            Method onFrameDraw3 = cbIface.getMethod("onFrameDraw", int.class, long.class);
            Method onFrameCommit = commitIface.getMethod("onFrameCommit", boolean.class);
            Object proxy = java.lang.reflect.Proxy.newProxyInstance(
                    cbIface.getClassLoader(),
                    new Class<?>[]{cbIface},
                    (p, method, args) -> {
                        if ("onFrameDraw".equals(method.getName()) && args != null && args.length == 2) {
                            ArrayList<Object> commits = new ArrayList<>();
                            for (Object cb : frameCallbacks) {
                                Object fc = onFrameDraw3.invoke(cb, args[0], args[1]);
                                if (fc != null) commits.add(fc);
                            }
                            if (commits.isEmpty()) return null;
                            return java.lang.reflect.Proxy.newProxyInstance(
                                    commitIface.getClassLoader(),
                                    new Class<?>[]{commitIface},
                                    (cp, cm, ca) -> {
                                        if ("onFrameCommit".equals(cm.getName()) && ca != null && ca.length == 1) {
                                            for (Object fc : commits) {
                                                onFrameCommit.invoke(fc, ca[0]);
                                            }
                                        }
                                        return null;
                                    });
                        }
                        return null;
                    });
            sHrSetFrameCallback.invoke(mThreadedRenderer, proxy);
        } catch (Throwable ignored) {
            // Optional RT frame callback forwarding.
        }
    }

    private static synchronized void ensureReflection() {
        if (sReflectReady) return;
        try {
            sThreadedRendererCls = Class.forName("android.view.ThreadedRenderer");
            Class<?> attachInfoCls = Class.forName("android.view.View$AttachInfo");
            sFrameInfoCls = Class.forName("android.graphics.FrameInfo");

            sTrCreate = requireMethod(sThreadedRendererCls, "create",
                    Context.class, boolean.class, String.class);
            sTrInitialize = requireMethod(sThreadedRendererCls, "initialize", Surface.class);
            sTrSetup = requireMethod(sThreadedRendererCls, "setup",
                    int.class, int.class, attachInfoCls, Rect.class);
            sTrDestroyHardwareResources = requireMethod(sThreadedRendererCls,
                    "destroyHardwareResources", View.class);
            sTrLightZ = optionalField(sThreadedRendererCls, "mLightZ");
            sTrLightRadius = optionalField(sThreadedRendererCls, "mLightRadius");
            sTrNextRtFrameCallbacks = optionalField(sThreadedRendererCls, "mNextRtFrameCallbacks");

            sHrSetRtAnimationsEnabledForWindow = requireMethod(
                    HardwareRenderer.class, "setRtAnimationsEnabledForWindow", boolean.class);
            sHrForceDrawNextFrame = requireMethod(HardwareRenderer.class, "forceDrawNextFrame");
            sHrSetStopped = requireMethod(HardwareRenderer.class, "setStopped", boolean.class);
            try {
                Class<?> fdcCls = Class.forName("android.graphics.HardwareRenderer$FrameDrawingCallback");
                sHrSetFrameCallback = HardwareRenderer.class.getDeclaredMethod("setFrameCallback", fdcCls);
                sHrSetFrameCallback.setAccessible(true);
            } catch (Throwable ignored) {
                sHrSetFrameCallback = null;
            }
            try {
                Class<?> hroCls = Class.forName("android.graphics.HardwareRendererObserver");
                sHrRemoveObserver = HardwareRenderer.class.getDeclaredMethod("removeObserver", hroCls);
                sHrRemoveObserver.setAccessible(true);
                Class<?> fmoCls = Class.forName("android.view.FrameMetricsObserver");
                sFmoGetRendererObserver = fmoCls.getDeclaredMethod("getRendererObserver");
                sFmoGetRendererObserver.setAccessible(true);
            } catch (Throwable ignored) {
                sHrRemoveObserver = null;
                sFmoGetRendererObserver = null;
            }
            sFrrSetFrameInfo = requireMethod(
                    HardwareRenderer.FrameRenderRequest.class, "setFrameInfo", sFrameInfoCls);

            sFrameInfoCtor = sFrameInfoCls.getDeclaredConstructor();
            sFrameInfoCtor.setAccessible(true);
            sFrameInfoSetVsync = requireMethod(sFrameInfoCls, "setVsync",
                    long.class, long.class, long.class, long.class,
                    long.class, long.class, long.class, long.class);
            sFrameInfoArray = optionalField(sFrameInfoCls, "frameInfo");

            sAttachRootView = requireField(attachInfoCls, "mRootView");
            sAttachHwAccel = requireField(attachInfoCls, "mHardwareAccelerated");
            sAttachHwAccelReq = requireField(attachInfoCls, "mHardwareAccelerationRequested");
            sAttachThreadedRenderer = requireField(attachInfoCls, "mThreadedRenderer");
            sAttachDrawingTime = requireField(attachInfoCls, "mDrawingTime");

            sViewPrivateFlags = requireField(View.class, "mPrivateFlags");
            sViewRecreateDisplayList = requireField(View.class, "mRecreateDisplayList");
            sViewFrameMetricsObservers = optionalField(View.class, "mFrameMetricsObservers");
            sViewRenderNode = optionalField(View.class, "mRenderNode");
            sViewBackgroundRenderNode = optionalField(View.class, "mBackgroundRenderNode");
            sViewUpdateDisplayListIfDirty = requireMethod(View.class, "updateDisplayListIfDirty");
            sViewDestroyHardwareResources = requireMethod(View.class, "destroyHardwareResources");
            try {
                sRnEndAllAnimators = RenderNode.class.getDeclaredMethod("endAllAnimators");
                sRnEndAllAnimators.setAccessible(true);
                sRnForceEndAnimators = RenderNode.class.getDeclaredMethod("forceEndAnimators");
                sRnForceEndAnimators.setAccessible(true);
            } catch (Throwable ignored) {
                sRnEndAllAnimators = null;
                sRnForceEndAnimators = null;
            }
            sReflectReady = true;
        } catch (Throwable t) {
            throw new IllegalStateException("HostHardwareRenderer reflection init failed: " + t, t);
        }
    }

    private static Method requireMethod(Class<?> cls, String name, Class<?>... params)
            throws NoSuchMethodException {
        Method m = cls.getDeclaredMethod(name, params);
        m.setAccessible(true);
        return m;
    }

    private static Field requireField(Class<?> cls, String name) throws NoSuchFieldException {
        Field f = cls.getDeclaredField(name);
        f.setAccessible(true);
        return f;
    }

    private static Field optionalField(Class<?> cls, String name) {
        try {
            Field f = cls.getDeclaredField(name);
            f.setAccessible(true);
            return f;
        } catch (Throwable ignored) {
            return null;
        }
    }
}
