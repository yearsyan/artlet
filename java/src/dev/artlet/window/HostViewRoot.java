package dev.artlet.window;

import android.app.Activity;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Point;
import android.graphics.Rect;
import android.os.Bundle;
import android.os.Handler;
import android.os.SystemClock;
import android.text.Editable;
import android.view.ActionMode;
import android.view.Choreographer;
import android.view.ContextMenu;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.KeyCharacterMap;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.PointerIcon;
import android.view.Surface;
import android.view.SurfaceControl;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.ViewConfiguration;
import android.view.ViewGroup;
import android.view.ViewParent;
import android.view.ViewTreeObserver;
import android.view.Window;
import android.view.WindowManager;
import android.view.accessibility.AccessibilityEvent;
import android.view.inputmethod.BaseInputConnection;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputConnection;
import android.widget.EditText;
import android.widget.TextView;

import com.android.internal.view.RootViewSurfaceTaker;

import dev.artlet.bootstrap.NativeBridge;
import dev.artlet.inspection.ViewTreeInspector;
import dev.artlet.services.DeviceState;
import dev.artlet.services.HostServiceRegistry;

import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicLong;

/**
 * Multi-window ViewParent & View$AttachInfo root adapter for Artlet.
 * Wires the main Activity DecorView + any overlay windows added via HostWindowManager (Dialogs,
 * Compose AlertDialogs, Popups) directly into Android's real Choreographer CALLBACK_TRAVERSAL
 * loop, delegates rendering to HostSoftwareRenderer (CPU Bitmap) or HostHardwareRenderer
 * (real ThreadedRenderer + Skia Ganesh GLES), routes MotionEvent/KeyEvent streams top-down,
 * and exports unified View + Compose SemanticsOwner snapshots.
 */
public final class HostViewRoot implements ViewParent, HostWindowManager.OverlayWindowListener {
    // Initial root/traversal events are confined to the Android main thread.
    private static boolean tracedFirstRoot;
    private static boolean tracedFirstLayout;
    private static boolean tracedFirstDraw;

    // Log traversal timing independently of frame statistics and pixel sampling.
    private static final boolean TRACE_FRAME_WORK =
            "1".equals(System.getenv("ARTLET_TRACE_FRAME_WORK"));

    public enum TraversalOutcome {
        COMMITTED,
        SKIPPED_CLEAN,
        DEFERRED_PREDRAW,
        INACTIVE,
        FAILED
    }

    private static final int CHOREOGRAPHER_CALLBACK_TRAVERSAL = 3;
    private static final AtomicLong sGenerationSeq = new AtomicLong(1L);
    private static volatile long sActiveForegroundGeneration = 0L;
    private static final ConcurrentHashMap<Long, HostViewRoot> sRootsBySurfaceControlId =
            new ConcurrentHashMap<>();
    private static volatile HostViewRoot sActiveRoot = null;

    private static final class WindowFrame {
        final View rootView;
        final boolean isDecor;
        WindowManager.LayoutParams params;
        Object attachInfo;
        Object backDispatcher;
        SurfaceControl control;
        SurfaceControl.Transaction pending;
        HostInputReceiver inputReceiver;
        long controlId;
        int left;
        int top;
        int width;
        int height;

        WindowFrame(View rootView, WindowManager.LayoutParams params) {
            this.rootView = rootView;
            this.isDecor = rootView != null && rootView.getClass().getName().endsWith("DecorView");
            this.params = params;
        }
    }

    private final Activity mActivity;
    private final java.util.WeakHashMap<Object, Rect[]> mDisplayFrames = new java.util.WeakHashMap<>();
    private final View mDecorView;
    private HostInputQueue mInputQueue;
    private SurfaceView mTakenSurface;
    private final HostContext mContext;
    private final HostWindowManager mWindowManager;
    private final Handler mMainHandler;
    private final HostRenderer mRenderer;
    // The presentation target can belong to a hardware underlay beneath a software window.
    private HostRenderer mFrameRenderer;
    // A software window can still contain independently accelerated SurfaceViews.
    private HostHardwareRenderer mLayerPresenter;
    private boolean mLayerPresenterFailed;
    private boolean mChildFramePending;
    private final List<WindowFrame> mOverlays = new ArrayList<>();

    private Object mDecorViewRootImpl;
    private Object mDecorInsetsController;
    private WindowFrame mFocusedWindow;
    private boolean mApplyInsetsRequested = true;
    private boolean mInApplyInsets = false;
    private HostWindowInsets.ComputedInsets mLastComputedInsets;
    private HostSystemBarsOverlay.StatusBarView mVirtualStatusBarView;
    private Object mVirtualStatusBarAttachInfo;
    private HostSystemBarsOverlay.NavBarView mVirtualNavBarView;
    private Object mVirtualNavBarAttachInfo;
    private final AtomicBoolean mChildSurfaceDirtyPosted = new AtomicBoolean(false);
    private Method mPostCallbackMethod;
    private Method mRemoveCallbacksMethod;
    private boolean mAttached = false;
    // A paused Activity can still be visible. Only the focused foreground root owns input,
    // a native presentation generation and a Choreographer traversal for the entire stack.
    private volatile boolean mVisible;
    private boolean mActive;
    private HostViewRoot mPresenter;
    private List<HostViewRoot> mUnderlays = Collections.emptyList();
    private final WindowFrame mMainWindow;
    private long mRootGeneration = 0L;
    private boolean mLayoutRequested = true;
    private boolean mDirty = true;
    private boolean mTraversalScheduled = false;
    private long mPendingInputSeq = 0L;
    private long mLastCommittedInputSeq = 0L;
    private long mLastCommittedRootGeneration = 0L;
    private enum TreeMode { NONE, MERGED, UNMERGED }

    // Active continuous touch gesture state (shared across Agent RPC touch/swipe/long-press and SDL).
    private boolean mTouchActive = false;
    private boolean mMultiTouchActive = false;
    private long mTouchDownTimeMs = 0L;
    private long mTouchLastEventTimeMs = 0L;
    private View mTouchTargetView = null;
    private int mTouchTargetOffsetX = 0;
    private int mTouchTargetOffsetY = 0;
    private int mTouchLastX = 0;
    private int mTouchLastY = 0;
    private int mTouchLastX1 = 0;
    private int mTouchLastY1 = 0;

    // Desktop pointer hover, secondary/middle mouse buttons, split keyboard, and IME composition state.
    private boolean mHoverActive = false;
    private View mHoverTargetView = null;
    private int mHoverTargetOffsetX = 0;
    private int mHoverTargetOffsetY = 0;
    private int mHoverLastX = 0;
    private int mHoverLastY = 0;
    private int mLastPointerIconType = PointerIcon.TYPE_ARROW;
    private int mConsumedButtonsMask = 0;
    private final Map<Integer, Long> mKeyDownTimes = new HashMap<>();
    private boolean mBackConsumedOnDown = false;
    private boolean mImeDeleteConsumed = false;
    private View mImeFocusedView = null;
    private InputConnection mImeConnection = null;
    private EditorInfo mImeEditorInfo = null;
    private boolean mImeComposingActive = false;
    private final int[] mLastImeRect = new int[]{-1, -1, -1, -1};

    private static volatile boolean sMotionReflectInit = false;
    private static Method sMotionSetActionButton;
    private static Method sPointerIconGetType;
    private static Field sPointerIconTypeField;

    private final Runnable mChildSurfaceDirtyRunnable = () -> {
        mChildSurfaceDirtyPosted.set(false);
        scheduleChildFrame();
    };

    private void scheduleChildFrame() {
        if (mAttached && mVisible) {
            mChildFramePending = true;
            scheduleTraversals();
        }
    }

    private final dev.artlet.services.VirtualDeviceConfig.ReloadListener mDeviceConfigListener =
            this::onDeviceConfigReloaded;

    private void onDeviceConfigReloaded(dev.artlet.services.VirtualDeviceConfig.Snapshot prev,
                                        dev.artlet.services.VirtualDeviceConfig.Snapshot next) {
        if (mMainHandler != null) {
            mMainHandler.post(() -> {
                if (!mAttached) return;
                mApplyInsetsRequested = true;
                mDirty = true;
                if (mVirtualStatusBarView != null) mVirtualStatusBarView.invalidate();
                if (mVirtualNavBarView != null) mVirtualNavBarView.invalidate();
                if (mVisible) {
                    requestLayout();
                }
            });
        }
    }

    private final Runnable mTraversalRunnable = () -> {
        mTraversalScheduled = false;
        try {
            int cause = HostVsyncScheduler.getActiveDispatchCause();
            if (cause == NativeBridge.FRAME_CAUSE_UNKNOWN) {
                cause = NativeBridge.FRAME_CAUSE_REALTIME_VSYNC;
            }
            HostRenderer.FrameTimingInfo timing = new HostRenderer.FrameTimingInfo(
                    true,
                    HostVsyncScheduler.getActiveVsyncId(),
                    HostVsyncScheduler.getActiveIntendedVsyncNs(),
                    HostVsyncScheduler.getActiveDeadlineNs(),
                    HostVsyncScheduler.getActivePresentationNs(),
                    HostVsyncScheduler.getActiveFrameIntervalNs());
            TraversalOutcome outcome = performTraversalsLocked(
                    mPendingInputSeq,
                    false,
                    cause,
                    timing, TreeMode.NONE);
            if (outcome == TraversalOutcome.FAILED && mActive) {
                dev.artlet.bootstrap.ArtletBootstrap.reportUncaughtError(
                        "traversal",
                        new IllegalStateException(
                                "Scheduled frame render/commit failed (" + getRendererName() + ")"));
            }
        } catch (Throwable t) {
            dev.artlet.bootstrap.ArtletBootstrap.reportUncaughtError("traversal", t);
        }
    };

    public HostViewRoot(Activity activity,
                        View decorView,
                        HostContext context,
                        Handler mainHandler,
                        int width,
                        int height) {
        this(activity, decorView, context, mainHandler, width, height, false);
    }

    public HostViewRoot(Activity activity,
                        View decorView,
                        HostContext context,
                        Handler mainHandler,
                        int width,
                        int height,
                        boolean useHardwareAcceleration) {
        mActivity = activity;
        mDecorView = decorView;
        mMainWindow = new WindowFrame(decorView, activity != null && activity.getWindow() != null
                ? activity.getWindow().getAttributes() : null);
        mContext = context;
        mWindowManager = context.getHostWindowManager();
        mMainHandler = mainHandler;
        String winName = activity != null ? activity.getClass().getSimpleName() : "ArtletWindow";
        if (useHardwareAcceleration) {
            mRenderer = new HostHardwareRenderer(context, winName, width, height);
        } else {
            mRenderer = new HostSoftwareRenderer(width, height);
        }
        mFrameRenderer = mRenderer;
        // HostViewRoot starts inactive until setActive(true); keep renderer stopped in sync.
        mRenderer.setActive(false);
        try {
            mPostCallbackMethod = Choreographer.class.getMethod(
                    "postCallback", int.class, Runnable.class, Object.class);
            mRemoveCallbacksMethod = Choreographer.class.getMethod(
                    "removeCallbacks", int.class, Runnable.class, Object.class);
        } catch (Throwable ignored) {
            mPostCallbackMethod = null;
            mRemoveCallbacksMethod = null;
        }
    }

    public Surface getSurface() {
        return mRenderer.getSurface();
    }

    public boolean isHardwareAccelerated() {
        return mRenderer.isHardwareAccelerated();
    }

    public String getRendererName() {
        return mFrameRenderer.name();
    }

    public long getRootGeneration() {
        return mRootGeneration;
    }

    public static long getActiveForegroundGeneration() {
        return sActiveForegroundGeneration;
    }

    public View getDecorView() {
        return mDecorView;
    }

    public long getLastCommittedInputSeq() {
        return mLastCommittedInputSeq;
    }

    public long getLastCommittedRootGeneration() {
        return mLastCommittedRootGeneration;
    }

    public boolean hasChildSurfaceDirtyPending() {
        if (mChildSurfaceDirtyPosted.get()) return true;
        for (HostViewRoot root : mUnderlays) {
            if (root.mChildSurfaceDirtyPosted.get()) return true;
        }
        return false;
    }

    public void syncPendingInputSeq(long seq) {
        if (seq > mPendingInputSeq) {
            mPendingInputSeq = seq;
        }
    }

    public int getWidth() {
        return mRenderer.getWidth();
    }

    public int getHeight() {
        return mRenderer.getHeight();
    }

    /**
     * Resizes the underlying rendering surface (CPU Bitmap or GPU ANativeWindow/ThreadedRenderer)
     * and refreshes the Context's live Display snapshot prior to Activity.onConfigurationChanged.
     */
    public boolean resizeSurface(int width, int height) {
        if (!mRenderer.isValid()) {
            return false;
        }
        if (mContext != null) {
            mContext.refreshDisplayInfoBestEffort();
        }
        if (!mRenderer.resize(width, height, mMainWindow.attachInfo)) {
            return false;
        }
        if (mLayerPresenter != null && !mLayerPresenter.resize(width, height, mMainWindow.attachInfo)) {
            if (mFrameRenderer == mLayerPresenter) activatePresenter(mRenderer);
            mLayerPresenter.release(null);
            mLayerPresenter = null;
            mLayerPresenterFailed = true;
        }
        for (Rect[] frames : mDisplayFrames.values()) {
            for (Rect frame : frames) frame.set(0, 0, width, height);
        }
        mApplyInsetsRequested = true;
        cancelWheelSession();
        dispatchHoverExitIfActive();
        return true;
    }

    /**
     * Propagates a new Configuration down the View & Compose hierarchy (including overlays) and
     * schedules full re-measure / re-layout / redraw.
     */
    public void dispatchConfigurationChangedAndRelayout(android.content.res.Configuration newConfig) {
        if (newConfig != null) {
            if (mDecorView != null) {
                try {
                    mDecorView.dispatchConfigurationChanged(new android.content.res.Configuration(newConfig));
                } catch (Throwable ignored) {
                    // Best-effort View configuration propagation.
                }
            }
            for (WindowFrame ov : new ArrayList<>(mOverlays)) {
                if (ov.rootView != null) {
                    try {
                        ov.rootView.dispatchConfigurationChanged(new android.content.res.Configuration(newConfig));
                    } catch (Throwable ignored) {
                        // Best-effort overlay configuration propagation.
                    }
                }
            }
        }
        if (mDecorView != null) {
            mDecorView.requestLayout();
            mDecorView.invalidate();
            reportFocusedImeRect(mDecorView.findFocus());
        }
        for (WindowFrame ov : new ArrayList<>(mOverlays)) {
            if (ov.rootView != null) {
                ov.rootView.requestLayout();
                ov.rootView.invalidate();
            }
        }
        mLayoutRequested = true;
        mDirty = true;
    }

    public boolean resizeAndDispatchConfiguration(int width, int height, android.content.res.Configuration newConfig) {
        if (!resizeSurface(width, height)) {
            return false;
        }
        dispatchConfigurationChangedAndRelayout(newConfig);
        return true;
    }

    public boolean isActive() {
        return mActive;
    }

    /** Release foreground ownership immediately, before we know if the next window occludes us. */
    public void pauseInput() {
        if (!mActive) return;
        cancelWheelSession();
        mLastSettledBottomView = null;
        mActive = false;
        mUnderlays = Collections.emptyList();
        mRootGeneration = 0L;
        if (sActiveRoot == this) {
            sActiveForegroundGeneration = 0L;
            sActiveRoot = null;
            notifyActiveRendererToNative("none", 0L, 0L);
        }
        if (mTouchActive) dispatchTouchCancel(mPendingInputSeq);
        dispatchHoverExitIfActive();
        mKeyDownTimes.clear();
        mConsumedButtonsMask = 0;
        cancelScheduledTraversal();
        // Stop independent presentation but retain this window's display lists until hidden.
        mFrameRenderer.setActive(false);
        mFrameRenderer = mRenderer;
        refreshWindowFocus();
    }

    public void setActive(boolean active) {
        if (!active) {
            pauseInput();
            mPresenter = null;
            setVisible(false);
            return;
        }
        mPresenter = null;
        if (mActive) return;
        mActive = true;
        activatePresenter(mRenderer);
        setVisible(true);
        mDirty = true;
        refreshWindowFocus();
    }

    private void activatePresenter(HostRenderer renderer) {
        if (mFrameRenderer != renderer) mFrameRenderer.setActive(false);
        mFrameRenderer = renderer;
        mRootGeneration = sGenerationSeq.getAndIncrement();
        sActiveForegroundGeneration = mRootGeneration;
        sActiveRoot = this;
        notifyActiveRendererToNative(renderer.name(), renderer.getSurfaceId(), mRootGeneration);
        renderer.setActive(true);
    }

    /** Link every visible underlay directly to the foreground root, bottom first. */
    public void setUnderlays(List<HostViewRoot> roots) {
        mUnderlays = roots;
        HostRenderer target = mRenderer;
        for (HostViewRoot root : roots) {
            root.pauseInput();
            root.mPresenter = this;
            root.setVisible(true);
            // A software Canvas cannot draw hardware bitmaps, RenderEffects or TextureViews.
            if (!target.isHardwareAccelerated() && root.isHardwareAccelerated()) target = root.mRenderer;
        }
        if (target != mFrameRenderer) activatePresenter(target);
        mDirty = true;
    }

    private void selectLayerPresenter(HostWindowScene scene) {
        // A hardware underlay already provides a mixed compositor. Keep the
        // window's own renderer and AttachInfo software-backed in either case.
        if (mRenderer.isHardwareAccelerated() || mLayerPresenterFailed ||
                (mFrameRenderer != mRenderer && mFrameRenderer != mLayerPresenter)) return;
        if (!scene.hasBufferLayer()) {
            if (mFrameRenderer == mLayerPresenter) activatePresenter(mRenderer);
            return;
        }
        if (mLayerPresenter == null) {
            try {
                mLayerPresenter = new HostHardwareRenderer(mContext, "SurfaceView compositor",
                        getWidth(), getHeight());
                mLayerPresenter.setupForRoot(mMainWindow.attachInfo);
            } catch (RuntimeException e) {
                if (mLayerPresenter != null) mLayerPresenter.release(null);
                mLayerPresenter = null;
                mLayerPresenterFailed = true;
                android.util.Log.w("HostViewRoot", "Using software layer composition", e);
                return;
            }
        }
        if (mFrameRenderer != mLayerPresenter) activatePresenter(mLayerPresenter);
    }

    private WindowFrame focusWindow() {
        for (int i = mOverlays.size() - 1; i >= 0; i--) {
            WindowFrame frame = mOverlays.get(i);
            int flags = frame.params == null ? 0 : frame.params.flags;
            if (frame.rootView.getVisibility() == View.VISIBLE
                    && (flags & WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE) == 0) return frame;
        }
        return mMainWindow;
    }

    // Focus and pointer targeting are independent. A non-focusable popup is
    // implicitly non-modal. Only a modal window receives touches beyond its bounds.
    private WindowFrame pointerWindow(int x, int y, boolean down) {
        WindowFrame target = mMainWindow;
        List<WindowFrame> outside = null;
        for (int i = mOverlays.size() - 1; i >= 0; i--) {
            WindowFrame frame = mOverlays.get(i);
            if (frame.rootView.getVisibility() != View.VISIBLE || frame.width <= 0 || frame.height <= 0) {
                continue;
            }
            int flags = frame.params == null ? 0 : frame.params.flags;
            boolean modal = (flags & (WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                    | WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL)) == 0;
            boolean inside = x >= frame.left && x < frame.left + frame.width
                    && y >= frame.top && y < frame.top + frame.height;
            if ((flags & WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE) == 0 && (inside || modal)) {
                target = frame;
                break;
            }
            if (down && (flags & WindowManager.LayoutParams.FLAG_WATCH_OUTSIDE_TOUCH) != 0) {
                if (outside == null) outside = new ArrayList<>();
                outside.add(frame);
            }
        }
        // PopupWindow may dismiss itself synchronously in response to ACTION_OUTSIDE.
        if (outside != null) {
            long now = SystemClock.uptimeMillis();
            for (WindowFrame frame : outside) {
                if (!mOverlays.contains(frame)) continue;
                MotionEvent event = obtainFingerMotionEvent(now, now, MotionEvent.ACTION_OUTSIDE,
                        x - frame.left, y - frame.top);
                try {
                    dispatchPointer(frame.rootView, event);
                } finally {
                    event.recycle();
                }
            }
        }
        return target;
    }

    private void refreshWindowFocus() {
        if (!mAttached) return;
        WindowFrame next = mActive ? focusWindow() : null;
        if (mFocusedWindow == next) return;
        WindowFrame previous = mFocusedWindow;
        mFocusedWindow = next;
        if (previous != null) {
            clearImeConnectionAndRect();
            dispatchFocus(previous, false);
        }
        if (next != null && mFocusedWindow == next) {
            dispatchFocus(next, true);
            reportFocusedImeRect(next.rootView.findFocus());
        }
    }

    private static void dispatchFocus(WindowFrame frame, boolean focused) {
        Object info = frame.attachInfo;
        if (info == null) return;
        setFieldIfPresent(info.getClass(), info, "mHasWindowFocus", focused);
        frame.rootView.dispatchWindowFocusChanged(focused);
        dispatchTreeObserverWindowFocusChange(info, focused);
    }

    private void setVisible(boolean visible) {
        if (mVisible == visible) return;
        mVisible = visible;
        mDirty = mLayoutRequested = visible;
        if (!mAttached) return;
        dispatchVisibility(mDecorView, mMainWindow.attachInfo, visible);
        for (WindowFrame ov : new ArrayList<>(mOverlays)) {
            dispatchVisibility(ov.rootView, ov.attachInfo, visible);
            if (!visible) mRenderer.destroySubtreeResources(ov.rootView);
        }
        if (!visible) mRenderer.destroyWindowHardwareResources(mDecorView);
    }

    private static void dispatchVisibility(View view, Object info, boolean visible) {
        if (view == null || info == null) return;
        int visibility = visible ? View.VISIBLE : View.GONE;
        setFieldIfPresent(info.getClass(), info, "mWindowVisibility", visibility);
        view.dispatchWindowVisibilityChanged(visibility);
        dispatchVisibilityAggregatedBestEffort(view, visible);
    }

    public boolean hasPendingTraversal() {
        return mActive && (mTraversalScheduled || mLayoutRequested || mDirty || mChildFramePending
                || mFrameRenderer.hasPendingRedraw());
    }

    public String dumpTreeJson(boolean unmergedCompose) {
        List<ViewTreeInspector.WindowLayer> layers = new ArrayList<>();
        for (HostViewRoot root : mUnderlays) root.appendTreeLayers(layers);
        appendTreeLayers(layers);
        return ViewTreeInspector.dumpTreeJson(layers, unmergedCompose);
    }

    private void appendTreeLayers(List<ViewTreeInspector.WindowLayer> layers) {
        if (mDecorView != null) {
            int mainFlags = mMainWindow.params != null ? mMainWindow.params.flags : 0;
            boolean mainTouchable = (mainFlags & WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE) == 0;
            boolean mainModal = mainTouchable && (mainFlags & (WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                    | WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL)) == 0;
            layers.add(new ViewTreeInspector.WindowLayer(
                    mDecorView, mMainWindow.left, mMainWindow.top, layers.size(), mainTouchable, mainModal));
        }
        for (WindowFrame ov : mOverlays) {
            if (ov.rootView != null && ov.rootView.getVisibility() == View.VISIBLE) {
                int flags = ov.params != null ? ov.params.flags : 0;
                boolean touchable = (flags & WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE) == 0;
                boolean modal = touchable && (flags & (WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                        | WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL)) == 0;
                layers.add(new ViewTreeInspector.WindowLayer(
                        ov.rootView, ov.left, ov.top, layers.size(), touchable, modal));
            }
        }
    }

    // Window.takeSurface gives the app a producer of its own. Keep it separate
    // from the renderer's surface, which still composites this window and overlays.
    // The existing BLAST path owns size, visibility, redraw and teardown callbacks.
    private void attachTakenSurface() {
        if (!(mDecorView instanceof RootViewSurfaceTaker)
                || !(mDecorView instanceof ViewGroup)) return;
        SurfaceHolder.Callback2 callback = ((RootViewSurfaceTaker) mDecorView).willYouTakeTheSurface();
        if (callback == null) return;
        mTakenSurface = new SurfaceView(mDecorView.getContext());
        mTakenSurface.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        mTakenSurface.getHolder().addCallback(callback);
        ((ViewGroup) mDecorView).addView(mTakenSurface,
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT);
    }

    public void attach() throws Exception {
        if (mAttached) return;

        mMainWindow.attachInfo = createAttachInfoForRoot(mDecorView, mMainWindow);
        mRenderer.setupForRoot(mMainWindow.attachInfo);
        if (NativeBridge.TRACE_STARTUP && !tracedFirstRoot) {
            tracedFirstRoot = true;
            NativeBridge.markStartup("root_renderer_ready");
        }
        attachTakenSurface();
        attachRootView(mDecorView, mMainWindow.attachInfo, /*isDecorView=*/true);
        mInputQueue = HostInputQueue.attach(mDecorView);
        seedWindowInsetsBestEffort(mRenderer.getWidth(), mRenderer.getHeight(), false);
        dev.artlet.services.VirtualDeviceConfig.addReloadListener(mDeviceConfigListener);
        mAttached = true;
        if (mVisible) dispatchVisibilityAggregatedBestEffort(mDecorView, true);
        refreshWindowFocus();

        if (mWindowManager != null) {
            mWindowManager.setOverlayWindowListener(this);
            // Replay any overlays added to HostWindowManager before attach() ran.
            for (View existing : new ArrayList<>(mWindowManager.getRootViews())) {
                if (existing != null && existing != mDecorView) {
                    WindowManager.LayoutParams lp = existing.getLayoutParams() instanceof WindowManager.LayoutParams
                            ? (WindowManager.LayoutParams) existing.getLayoutParams()
                            : new WindowManager.LayoutParams();
                    onOverlayAdded(existing, lp);
                }
            }
        }
    }

    public void detachAndRelease() {
        cancelWheelSession();
        mLastSettledBottomView = null;
        dispatchHoverExitIfActive();
        mKeyDownTimes.clear();
        mConsumedButtonsMask = 0;
        clearImeConnectionAndRect();
        cancelScheduledTraversal();
        long prevGen = mRootGeneration;
        mRootGeneration = 0L;
        if (mFrameRenderer != mRenderer) {
            mFrameRenderer.setActive(false);
            mFrameRenderer = mRenderer;
        }
        mActive = false;
        mVisible = false;
        mFocusedWindow = null;
        mUnderlays = Collections.emptyList();
        mPresenter = null;
        mAttached = false;
        if (mTakenSurface != null) {
            ((ViewGroup) mDecorView).removeView(mTakenSurface);
            mTakenSurface = null;
        }
        if (mInputQueue != null) {
            HostInputQueue queue = mInputQueue;
            mInputQueue = null;
            queue.dispose();
        }
        if (prevGen != 0L && sActiveForegroundGeneration == prevGen) {
            sActiveForegroundGeneration = 0L;
            if (sActiveRoot == this) sActiveRoot = null;
            notifyActiveRendererToNative("none", 0L, 0L);
        }
        if (sActiveForegroundGeneration == 0L) {
            // Terminal foreground root destroyed before a scheduled traversal ran: release any
            // awaiting input sequences so wait-idle cannot stall permanently.
            dev.artlet.bootstrap.ArtletBootstrap.ackAwaitingInputSeqs();
        }
        if (mMainHandler != null) {
            mMainHandler.removeCallbacks(mChildSurfaceDirtyRunnable);
        }
        mChildSurfaceDirtyPosted.set(false);
        dev.artlet.services.VirtualDeviceConfig.removeReloadListener(mDeviceConfigListener);
        detachVirtualSystemBars();
        if (mWindowManager != null) {
            mWindowManager.setOverlayWindowListener(null);
        }
        List<WindowFrame> snapshot = new ArrayList<>(mOverlays);
        mOverlays.clear();
        for (WindowFrame ov : snapshot) {
            detachOverlayWindow(ov);
        }
        if (mDecorView != null) {
            mRenderer.unregisterFrameMetricsObservers(mDecorView);
            detachDecorChildrenBestEffort(mDecorView);
        }
        if (mLayerPresenter != null) {
            mLayerPresenter.release(null);
            mLayerPresenter = null;
        }
        mRenderer.release(mDecorView);
        releaseWindowSurface(mMainWindow);
    }

    private void releaseWindowSurface(WindowFrame frame) {
        if (frame.inputReceiver != null) {
            frame.inputReceiver.close();
            frame.inputReceiver = null;
        }
        if (frame.controlId > 0L) sRootsBySurfaceControlId.remove(frame.controlId, this);
        frame.controlId = 0L;
        try {
            if (frame.pending != null) {
                flushPendingSurfaceTransactions(frame);
                frame.pending.close();
                frame.pending = null;
            }
        } finally {
            if (frame.control != null) {
                frame.control.release();
                frame.control = null;
            }
        }
    }

    private static HostViewRoot childFrameTarget(long rootScId) {
        HostViewRoot target = (rootScId > 0L) ? sRootsBySurfaceControlId.get(rootScId) : null;
        return target != null ? target : sActiveRoot;
    }

    // The native wake descriptor is drained on the main Looper.
    static void onVulkanFrame(long rootScId) {
        HostViewRoot target = childFrameTarget(rootScId);
        if (target != null) target.scheduleChildFrame();
    }

    /**
     * Called from C++ HostSurfaceRegistry when a child SurfaceView/BLASTBufferQueue publishes a
     * new RGBA frame (e.g. from GLSurfaceView GLThread or Flutter Raster thread) or applies a
     * SurfaceControl transaction. Coalesces a single redraw onto the Android main Looper.
     */
    public static void onNativeChildSurfaceUpdated(long rootScId, long surfaceId) {
        HostViewRoot target = childFrameTarget(rootScId);
        if (target != null && target.mVisible && target.mAttached && target.mMainHandler != null) {
            if (target.mChildSurfaceDirtyPosted.compareAndSet(false, true)) {
                target.mMainHandler.post(target.mChildSurfaceDirtyRunnable);
            }
        }
    }

    private void flushPendingSurfaceTransactions(WindowFrame frame) {
        if (frame.pending != null) {
            try {
                frame.pending.apply();
            } catch (Throwable ignored) {
                // Best-effort SurfaceControl transaction flush.
            }
        }
    }

    private List<HostChildLayer> snapshotChildLayers(WindowFrame frame) {
        if (frame.controlId <= 0L) {
            return Collections.emptyList();
        }
        try {
            HostChildLayer[] arr = NativeBridge.nativeSnapshotCompositedLayers(frame.controlId);
            if (arr != null && arr.length > 0) {
                return Arrays.asList(arr);
            }
        } catch (Throwable ignored) {
            // Standalone Java tests may run without NativeBridge registered.
        }
        return Collections.emptyList();
    }

    // ---- HostWindowManager.OverlayWindowListener (Dialogs / Compose AlertDialog / Popups) ----

    @Override
    public void onOverlayAdded(View view, WindowManager.LayoutParams params) {
        if (view == null || view == mDecorView) return;
        for (WindowFrame existing : mOverlays) {
            if (existing.rootView == view) return;
        }
        WindowFrame ov = new WindowFrame(view, params);
        try {
            ov.attachInfo = createAttachInfoForRoot(view, ov);
            ov.backDispatcher = extractBackDispatcherFromAttachInfo(ov.attachInfo);
            attachRootView(view, ov.attachInfo, ov.isDecor);
        } catch (Throwable t) {
            // Roll back partial attachment and do not insert a broken overlay into mOverlays.
            detachOverlayWindow(ov);
            System.err.println("[Artlet][Overlay] Failed to attach overlay window: " + t);
            t.printStackTrace(System.err);
            return;
        }
        mOverlays.add(ov);
        cancelWheelSession();
        refreshWindowFocus();
        dispatchHoverExitIfActive();
        mLayoutRequested = true;
        mDirty = true;
        scheduleTraversals();
    }

    @Override
    public void onOverlayUpdated(View view, WindowManager.LayoutParams params) {
        for (WindowFrame ov : mOverlays) {
            if (ov.rootView == view) {
                ov.params = params;
                refreshWindowFocus();
                mLayoutRequested = true;
                mDirty = true;
                scheduleTraversals();
                return;
            }
        }
    }

    @Override
    public void onOverlayRemoved(View view) {
        WindowFrame removed = null;
        for (int i = mOverlays.size() - 1; i >= 0; i--) {
            if (mOverlays.get(i).rootView == view) {
                removed = mOverlays.remove(i);
                break;
            }
        }
        if (removed != null) {
            if (removed.rootView == mWheelWindow || removed.rootView == mWheelBottomWindow) {
                cancelWheelSession();
            }
            refreshWindowFocus();
            dispatchHoverExitIfActive();
            detachOverlayWindow(removed);
            mDirty = true;
            scheduleTraversals();
        }
    }

    private void detachOverlayWindow(WindowFrame ov) {
        if (ov == null || ov.rootView == null) return;
        mRenderer.unregisterFrameMetricsObservers(ov.rootView);
        try {
            if (ov.isDecor) {
                detachDecorChildrenBestEffort(ov.rootView);
            } else {
                detachViewBestEffort(ov.rootView);
            }
        } finally {
            clearParentBestEffort(ov.rootView);
            mRenderer.destroySubtreeResources(ov.rootView);
            releaseWindowSurface(ov);
        }
    }

    public TraversalOutcome performTraversalsNow(long inputSeq, boolean forceRender) {
        return performTraversalsNow(inputSeq, forceRender, NativeBridge.FRAME_CAUSE_UNKNOWN);
    }

    public TraversalOutcome performTraversalsNow(long inputSeq, boolean forceRender, int frameCause) {
        if (inputSeq > mPendingInputSeq) {
            mPendingInputSeq = inputSeq;
        }
        return performTraversalsLocked(mPendingInputSeq, forceRender, frameCause, null, TreeMode.NONE);
    }

    public TraversalOutcome captureFrame(boolean unmerged) {
        return performTraversalsLocked(mPendingInputSeq, true, NativeBridge.FRAME_CAUSE_CTL_FORCED_COMMIT, null,
                unmerged ? TreeMode.UNMERGED : TreeMode.MERGED);
    }

    private TraversalOutcome performTraversalsLocked(long inputSeq,
                                                     boolean forceRender,
                                                     int frameCause,
                                                     HostRenderer.FrameTimingInfo frameTiming,
                                                     TreeMode treeMode) {
        if (!mActive || mDecorView == null) {
            if (sActiveForegroundGeneration == 0L) {
                dev.artlet.bootstrap.ArtletBootstrap.ackAwaitingInputSeqs();
            }
            return TraversalOutcome.INACTIVE;
        }
        if (!mFrameRenderer.isValid()) {
            return TraversalOutcome.FAILED;
        }
        boolean pendingRedraw = mChildFramePending || mFrameRenderer.hasPendingRedraw();
        if (!forceRender && !mLayoutRequested && !mDirty && !mApplyInsetsRequested && !pendingRedraw) {
            dev.artlet.bootstrap.ArtletBootstrap.ackAwaitingInputSeqs();
            return TraversalOutcome.SKIPPED_CLEAN;
        }
        final int effectiveCause = (!forceRender && !mLayoutRequested && !mDirty
                && !mApplyInsetsRequested && !mChildFramePending && pendingRedraw)
                ? NativeBridge.FRAME_CAUSE_RENDERER_RETRY
                : frameCause;

        final long traversalStartNs = System.nanoTime();

        // Clear this before visiting underlays. An invalidation from any window's layout
        // or pre-draw callback must survive until the next traversal.
        boolean childOnly = mChildFramePending && !mDirty && !mLayoutRequested
                && !mApplyInsetsRequested && !forceRender && mOverlays.isEmpty()
                && mUnderlays.isEmpty() && mLayerPresenter != null && mFrameRenderer == mLayerPresenter;
        mChildFramePending = false;
        mDirty = false;
        long transactionSerial = HostChildLayer.nativeBeginFrame();
        HostWindowScene scene = new HostWindowScene();
        for (HostViewRoot root : mUnderlays) {
            if (!root.prepareWindow(scene)) return TraversalOutcome.DEFERRED_PREDRAW;
        }
        if (!prepareWindow(scene)) return TraversalOutcome.DEFERRED_PREDRAW;
        selectLayerPresenter(scene);
        scene.reuseSoftwareContent = childOnly && !mDirty && !mLayoutRequested
                && mFrameRenderer == mLayerPresenter && scene.layers.size() == 1;
        // Draw device chrome only once, using the foreground window's insets and appearance.
        int appLayerCount = scene.layers.size();
        appendVirtualSystemBarLayers(scene, getWidth(), getHeight(), mLastComputedInsets);

        long drawingTime = android.view.animation.AnimationUtils.currentAnimationTimeMillis();
        long targetInputSeq = Math.max(inputSeq, mLastCommittedInputSeq);
        final boolean diag = HostVsyncScheduler.isDiagEnabled();
        if (NativeBridge.TRACE_STARTUP && !tracedFirstDraw) {
            tracedFirstDraw = true;
            NativeBridge.markStartup("first_draw_begin");
        }
        final long drawStartNs = diag ? System.nanoTime() : 0L;
        final long vsyncId = (frameTiming != null && frameTiming.fromChoreographer) ? frameTiming.vsyncId : 0L;
        final long intendedVsyncNs = (frameTiming != null && frameTiming.fromChoreographer)
                ? frameTiming.intendedVsyncNs : 0L;
        final long clockOff = HostVsyncScheduler.getClockOffsetNs();
        final long[] awaitingInputSeqs = dev.artlet.bootstrap.ArtletBootstrap.peekAwaitingInputSeqs();
        if (awaitingInputSeqs != null && awaitingInputSeqs.length > 0) {
            try {
                NativeBridge.nativeSetPendingCommitInputSeqs(awaitingInputSeqs);
            } catch (Throwable ignored) {
                // Standalone Java tests without NativeBridge.
            }
        }
        HostRenderer.DrawResult result;
        try {
            result = mFrameRenderer.drawAndCommit(
                    scene,
                    drawingTime,
                    traversalStartNs,
                    frameTiming,
                    mRootGeneration,
                    targetInputSeq,
                    forceRender,
                    () -> {
                        // Frame timing must not trigger accessibility traversal, JSON encoding
                        // and native tree parsing. Only an inspection needs a same-frame tree.
                        String json = null;
                        long treeDumpNs = 0L;
                        if (treeMode != TreeMode.NONE) {
                            long t0 = diag ? System.nanoTime() : 0L;
                            List<ViewTreeInspector.WindowLayer> layers = new ArrayList<>(appLayerCount);
                            for (int i = 0; i < appLayerCount; i++) {
                                HostWindowScene.Layer layer = scene.layers.get(i);
                                layers.add(new ViewTreeInspector.WindowLayer(
                                        layer.view, layer.left, layer.top, i, layer.touchable, layer.modal));
                            }
                            json = ViewTreeInspector.dumpTreeJson(layers, treeMode == TreeMode.UNMERGED);
                            if (diag) treeDumpNs = System.nanoTime() - t0;
                        }
                        if (diag) {
                            try {
                                NativeBridge.nativePrepareFrameCommit(
                                        effectiveCause,
                                        vsyncId,
                                        intendedVsyncNs > 0L ? (intendedVsyncNs - clockOff) : 0L,
                                        traversalStartNs - clockOff,
                                        drawStartNs - clockOff,
                                        treeDumpNs);
                            } catch (Throwable ignored) {
                                // Standalone Java tests without NativeBridge.
                            }
                        }
                        return json;
                    });
        } finally {
            if (awaitingInputSeqs != null && awaitingInputSeqs.length > 0) {
                try {
                    NativeBridge.nativeSetPendingCommitInputSeqs(null);
                } catch (Throwable ignored) {
                    // Standalone Java tests without NativeBridge.
                }
            }
        }

        if (result == HostRenderer.DrawResult.COMMITTED) {
            if (TRACE_FRAME_WORK) {
                long elapsedNs = System.nanoTime() - traversalStartNs;
                System.err.println("[Artlet][FRAME_WORK] " + System.currentTimeMillis() + " " + elapsedNs);
            }
            dev.artlet.bootstrap.ArtletBootstrap.clearAwaitingInputSeqs(awaitingInputSeqs);
            if (targetInputSeq > mLastCommittedInputSeq) {
                mLastCommittedInputSeq = targetInputSeq;
            }
            mLastCommittedRootGeneration = mRootGeneration;
            HostChildLayer.nativeFrameCommitted(transactionSerial);
            for (int i = 0; i < appLayerCount; i++) {
                dispatchTreeObserverFrameCommitCallbacks(scene.layers.get(i).attachInfo);
            }
            if (mFrameRenderer.hasPendingRedraw()) {
                mDirty = true;
                scheduleTraversals();
            }
            return TraversalOutcome.COMMITTED;
        }
        if (result == HostRenderer.DrawResult.SKIPPED_CLEAN) {
            dev.artlet.bootstrap.ArtletBootstrap.ackAwaitingInputSeqs();
            return TraversalOutcome.SKIPPED_CLEAN;
        }
        if (result == HostRenderer.DrawResult.INACTIVE) {
            if (sActiveForegroundGeneration == 0L) {
                dev.artlet.bootstrap.ArtletBootstrap.ackAwaitingInputSeqs();
            }
            return TraversalOutcome.INACTIVE;
        }
        return TraversalOutcome.FAILED;
    }

    /** Prepare each visible Activity on its own AttachInfo, without presenting intermediate frames. */
    private boolean prepareWindow(HostWindowScene scene) {
        if (!mActive) mDirty = mChildFramePending = false;

        int width = mRenderer.getWidth();
        int height = mRenderer.getHeight();
        HostWindowInsets.ComputedInsets activeInsets = computeCurrentWindowInsets(width, height);
        boolean insetsChanged = mLastComputedInsets == null
                || !activeInsets.windowInsets.equals(mLastComputedInsets.windowInsets);
        if (mApplyInsetsRequested || insetsChanged) {
            mApplyInsetsRequested = false;
            boolean shouldDispatch = insetsChanged
                    || !android.view.WindowInsets.CONSUMED.equals(activeInsets.windowInsets);
            applyWindowInsetsLocked(activeInsets, width, height, shouldDispatch);
        }

        boolean didLayout = mLayoutRequested || mMainWindow.width == 0 || mMainWindow.height == 0;
        if (didLayout) {
            mLayoutRequested = false;
            if (layoutWindow(mMainWindow, width, height, false)) {
                mLayoutRequested = false;
                layoutWindow(mMainWindow, width, height, true);
            }
        }

        if (NativeBridge.TRACE_STARTUP && !tracedFirstLayout && didLayout) {
            tracedFirstLayout = true;
            NativeBridge.markStartup("first_layout");
        }

        // Capture a stable ordered overlay snapshot so reentrant add/remove during layout
        // or draw cannot mutate the list under iteration or desynchronize tree vs pixels.
        List<WindowFrame> overlaySnapshot = new ArrayList<>(mOverlays);
        for (WindowFrame ov : overlaySnapshot) {
            layoutWindow(ov, width, height);
        }

        if (didLayout) {
            dispatchTreeObserverGlobalLayout(mMainWindow.attachInfo);
            for (WindowFrame ov : overlaySnapshot) {
                dispatchTreeObserverGlobalLayout(ov.attachInfo);
            }
        }

        // Honor OnPreDrawListener across both DecorView and visible overlays, including
        // forced traversals; cancellation defers drawing without publishing an unadjusted frame.
        boolean cancelDraw = dispatchTreeObserverPreDraw(mMainWindow.attachInfo);
        flushPendingSurfaceTransactions(mMainWindow);
        for (WindowFrame ov : overlaySnapshot) {
            if (ov.rootView != null && ov.rootView.getVisibility() == View.VISIBLE) {
                flushPendingSurfaceTransactions(ov);
                if (dispatchTreeObserverPreDraw(ov.attachInfo)) {
                    cancelDraw = true;
                }
            }
        }
        if (cancelDraw) {
            mDirty = true;
            scheduleTraversals();
            return false;
        }

        dispatchTreeObserverDraw(mMainWindow.attachInfo);
        for (WindowFrame ov : overlaySnapshot) {
            if (ov.rootView != null && ov.rootView.getVisibility() == View.VISIBLE) {
                dispatchTreeObserverDraw(ov.attachInfo);
            }
        }
        flushPendingSurfaceTransactions(mMainWindow);
        List<HostChildLayer> childLayers = snapshotChildLayers(mMainWindow);

        scene.layers.add(new HostWindowScene.Layer(mDecorView, mMainWindow.attachInfo,
                mMainWindow.left, mMainWindow.top, mMainWindow.params, childLayers, mRenderer));
        for (WindowFrame ov : overlaySnapshot) {
            if (ov.width > 0 && ov.height > 0 && ov.rootView.getVisibility() == View.VISIBLE) {
                flushPendingSurfaceTransactions(ov);
                scene.layers.add(new HostWindowScene.Layer(ov.rootView, ov.attachInfo,
                        ov.left, ov.top, ov.params, snapshotChildLayers(ov), mRenderer));
            }
        }
        return true;
    }

    private void layoutWindow(WindowFrame ov, int screenW, int screenH) {
        if (layoutWindow(ov, screenW, screenH, false)) {
            layoutWindow(ov, screenW, screenH, true);
        }
    }

    private boolean layoutWindow(WindowFrame ov, int screenW, int screenH, boolean secondPass) {
        View v = ov.rootView;
        if (v == null) return false;
        WindowManager.LayoutParams lp = ov.params != null ? ov.params : new WindowManager.LayoutParams();

        // A zero-width window can observe keyboard layout changes without
        // contributing a visible or touchable surface. Keep it in layout.
        v.measure(windowMeasureSpec(lp.width, screenW), windowMeasureSpec(lp.height, screenH));
        int mw = v.getMeasuredWidth();
        int mh = v.getMeasuredHeight();

        int gravity = lp.gravity != 0 ? lp.gravity : Gravity.CENTER;
        int hGrav = gravity & Gravity.HORIZONTAL_GRAVITY_MASK;
        int vGrav = gravity & Gravity.VERTICAL_GRAVITY_MASK;

        int left;
        if (hGrav == Gravity.LEFT || hGrav == Gravity.START) {
            left = lp.x;
        } else if (hGrav == Gravity.RIGHT || hGrav == Gravity.END) {
            left = screenW - mw - lp.x;
        } else {
            left = (screenW - mw) / 2 + lp.x;
        }

        int top;
        if (vGrav == Gravity.TOP) {
            top = lp.y;
        } else if (vGrav == Gravity.BOTTOM) {
            top = screenH - mh - lp.y;
        } else {
            top = (screenH - mh) / 2 + lp.y;
        }

        ov.left = Math.max(0, Math.min(left, Math.max(0, screenW - mw)));
        ov.top = Math.max(0, Math.min(top, Math.max(0, screenH - mh)));
        ov.width = mw;
        ov.height = mh;

        if (ov.attachInfo != null) {
            setFieldIfPresent(ov.attachInfo.getClass(), ov.attachInfo, "mWindowLeft", ov.left);
            setFieldIfPresent(ov.attachInfo.getClass(), ov.attachInfo, "mWindowTop", ov.top);
        }
        return HostLayout.layout(v, mw, mh, secondPass);
    }

    private static int windowMeasureSpec(int requested, int available) {
        int size = requested >= 0 ? Math.min(requested, available) : available;
        int mode = requested == ViewGroup.LayoutParams.WRAP_CONTENT
                ? View.MeasureSpec.AT_MOST : View.MeasureSpec.EXACTLY;
        return View.MeasureSpec.makeMeasureSpec(size, mode);
    }

    public void scheduleTraversals() {
        if (!mAttached || !mVisible || mTraversalScheduled) return;
        if (mPresenter != null) {
            mPresenter.mDirty = true;
            mPresenter.scheduleTraversals();
            return;
        }
        if (!mActive) return;
        mTraversalScheduled = true;
        if (mPostCallbackMethod != null) {
            try {
                Choreographer choreographer = Choreographer.getInstance();
                mPostCallbackMethod.invoke(
                        choreographer, CHOREOGRAPHER_CALLBACK_TRAVERSAL, mTraversalRunnable, null);
                return;
            } catch (Throwable ignored) {
                // Fall back to direct main Handler post if Choreographer is unavailable.
            }
        }
        mMainHandler.post(mTraversalRunnable);
    }

    private static void ensureDesktopInputReflection() {
        if (sMotionReflectInit) return;
        sMotionReflectInit = true;
        try {
            sMotionSetActionButton = MotionEvent.class.getMethod("setActionButton", int.class);
            sMotionSetActionButton.setAccessible(true);
        } catch (Throwable ignored) {
            sMotionSetActionButton = null;
        }
        try {
            sPointerIconGetType = PointerIcon.class.getMethod("getType");
            sPointerIconGetType.setAccessible(true);
        } catch (Throwable ignored) {
            sPointerIconGetType = null;
        }
        try {
            sPointerIconTypeField = PointerIcon.class.getDeclaredField("mType");
            sPointerIconTypeField.setAccessible(true);
        } catch (Throwable ignored) {
            sPointerIconTypeField = null;
        }
    }

    private static MotionEvent obtainFingerMotionEvent(long downTime,
                                                       long eventTime,
                                                       int action,
                                                       float x,
                                                       float y) {
        MotionEvent.PointerProperties[] props = new MotionEvent.PointerProperties[1];
        props[0] = new MotionEvent.PointerProperties();
        props[0].id = 0;
        props[0].toolType = MotionEvent.TOOL_TYPE_FINGER;

        MotionEvent.PointerCoords[] coords = new MotionEvent.PointerCoords[1];
        coords[0] = new MotionEvent.PointerCoords();
        coords[0].x = x;
        coords[0].y = y;
        coords[0].pressure = 1.0f;
        coords[0].size = 1.0f;

        return MotionEvent.obtain(
                downTime,
                eventTime,
                action,
                1,
                props,
                coords,
                0,
                0,
                1.0f,
                1.0f,
                HostServiceRegistry.DEVICE_ID_VIRTUAL_MOUSE,
                0,
                InputDevice.SOURCE_TOUCHSCREEN,
                0);
    }

    private static MotionEvent obtainTwoFingerMotionEvent(long downTime,
                                                          long eventTime,
                                                          int action,
                                                          float x0,
                                                          float y0,
                                                          float x1,
                                                          float y1,
                                                          int metaState) {
        MotionEvent.PointerProperties[] props = new MotionEvent.PointerProperties[2];
        props[0] = new MotionEvent.PointerProperties();
        props[0].id = 0;
        props[0].toolType = MotionEvent.TOOL_TYPE_FINGER;
        props[1] = new MotionEvent.PointerProperties();
        props[1].id = 1;
        props[1].toolType = MotionEvent.TOOL_TYPE_FINGER;

        MotionEvent.PointerCoords[] coords = new MotionEvent.PointerCoords[2];
        coords[0] = new MotionEvent.PointerCoords();
        coords[0].x = x0;
        coords[0].y = y0;
        coords[0].pressure = 1.0f;
        coords[0].size = 1.0f;
        coords[1] = new MotionEvent.PointerCoords();
        coords[1].x = x1;
        coords[1].y = y1;
        coords[1].pressure = 1.0f;
        coords[1].size = 1.0f;

        return MotionEvent.obtain(
                downTime,
                eventTime,
                action,
                2,
                props,
                coords,
                metaState,
                0,
                1.0f,
                1.0f,
                HostServiceRegistry.DEVICE_ID_VIRTUAL_MOUSE,
                0,
                InputDevice.SOURCE_TOUCHSCREEN,
                0);
    }

    private static MotionEvent obtainMouseMotionEvent(long downTime,
                                                      long eventTime,
                                                      int action,
                                                      float x,
                                                      float y,
                                                      int buttonState,
                                                      int metaState,
                                                      float hScroll,
                                                      float vScroll) {
        MotionEvent.PointerProperties[] props = new MotionEvent.PointerProperties[1];
        props[0] = new MotionEvent.PointerProperties();
        props[0].id = 0;
        props[0].toolType = MotionEvent.TOOL_TYPE_MOUSE;

        MotionEvent.PointerCoords[] coords = new MotionEvent.PointerCoords[1];
        coords[0] = new MotionEvent.PointerCoords();
        coords[0].x = x;
        coords[0].y = y;
        coords[0].pressure = (buttonState != 0) ? 1.0f : 0.0f;
        coords[0].size = 0.0f;
        if (action == MotionEvent.ACTION_SCROLL) {
            coords[0].setAxisValue(MotionEvent.AXIS_HSCROLL, hScroll);
            coords[0].setAxisValue(MotionEvent.AXIS_VSCROLL, vScroll);
        }

        return MotionEvent.obtain(
                downTime,
                eventTime,
                action,
                1,
                props,
                coords,
                metaState,
                buttonState,
                1.0f,
                1.0f,
                HostServiceRegistry.DEVICE_ID_VIRTUAL_MOUSE,
                0,
                InputDevice.SOURCE_MOUSE,
                0);
    }

    private static void setMotionActionButton(MotionEvent ev, int actionButton) {
        ensureDesktopInputReflection();
        if (sMotionSetActionButton != null && actionButton != 0) {
            try {
                sMotionSetActionButton.invoke(ev, actionButton);
            } catch (Throwable ignored) {
                // Best-effort action button tag.
            }
        }
    }

    private static int extractPointerIconType(PointerIcon icon) {
        if (icon == null) return PointerIcon.TYPE_ARROW;
        ensureDesktopInputReflection();
        if (sPointerIconGetType != null) {
            try {
                Object v = sPointerIconGetType.invoke(icon);
                if (v instanceof Integer) return (Integer) v;
            } catch (Throwable ignored) {
                // Fall through to field read.
            }
        }
        if (sPointerIconTypeField != null) {
            try {
                return sPointerIconTypeField.getInt(icon);
            } catch (Throwable ignored) {
                // Default arrow.
            }
        }
        return PointerIcon.TYPE_ARROW;
    }

    private void updateNativePointerIcon(int pointerIconType) {
        if (pointerIconType == mLastPointerIconType) return;
        mLastPointerIconType = pointerIconType;
        try {
            NativeBridge.nativeSetPointerIcon(pointerIconType);
        } catch (Throwable ignored) {
            // Standalone Java tests without NativeBridge.
        }
    }

    private static View findDeepestVisibleViewAt(View root, float x, float y) {
        if (root == null || root.getVisibility() != View.VISIBLE) return null;
        if (x < 0f || y < 0f || x >= root.getWidth() || y >= root.getHeight()) return null;
        if (root instanceof ViewGroup) {
            ViewGroup vg = (ViewGroup) root;
            for (int i = vg.getChildCount() - 1; i >= 0; i--) {
                View child = vg.getChildAt(i);
                if (child == null || child.getVisibility() != View.VISIBLE) continue;
                float cx = x + vg.getScrollX() - child.getLeft() - child.getTranslationX();
                float cy = y + vg.getScrollY() - child.getTop() - child.getTranslationY();
                View hit = findDeepestVisibleViewAt(child, cx, cy);
                if (hit != null) return hit;
            }
        }
        return root;
    }

    private int resolvePointerIconForHover(View target, MotionEvent moveEv, float localX, float localY) {
        try {
            PointerIcon resolved = target.onResolvePointerIcon(moveEv, 0);
            if (resolved != null) {
                int t = extractPointerIconType(resolved);
                if (t != PointerIcon.TYPE_DEFAULT && t != PointerIcon.TYPE_ARROW) {
                    return t;
                }
            }
        } catch (Throwable ignored) {
            // Fall through to view-hierarchy heuristic.
        }
        View hit = findDeepestVisibleViewAt(target, localX, localY);
        while (hit != null) {
            try {
                PointerIcon custom = hit.getPointerIcon();
                if (custom != null) {
                    int t = extractPointerIconType(custom);
                    if (t != PointerIcon.TYPE_DEFAULT && t != PointerIcon.TYPE_ARROW) {
                        return t;
                    }
                }
            } catch (Throwable ignored) {
                // Ignore custom pointer icon lookup failure.
            }
            if (hit instanceof EditText || hit.onCheckIsTextEditor()) {
                return PointerIcon.TYPE_TEXT;
            }
            if (hit.isClickable() || hit.isLongClickable() || hit.isContextClickable()) {
                return PointerIcon.TYPE_HAND;
            }
            ViewParent p = hit.getParent();
            hit = (p instanceof View) ? (View) p : null;
        }
        return PointerIcon.TYPE_ARROW;
    }

    /**
     * Dispatches desktop mouse hover events (ACTION_HOVER_ENTER / MOVE / EXIT) via Android's
     * real View.dispatchGenericMotionEvent(SOURCE_MOUSE). Intentionally does NOT force mDirty=true
     * when no View/Compose/Flutter widget invalidates itself, keeping static hover CPU near zero.
     */
    public void dispatchHoverEvent(int action, int x, int y, int buttonState, int metaState) {
        if (!mActive || mDecorView == null) {
            dispatchHoverExitIfActive();
            return;
        }
        if (action == 2 /* HOVER_EXIT */) {
            dispatchHoverExitIfActive();
            return;
        }
        WindowFrame window = pointerWindow(x, y, false);
        View target = window.rootView;
        int offX = window.left;
        int offY = window.top;
        if (target == null) {
            dispatchHoverExitIfActive();
            return;
        }
        if (mHoverActive && mHoverTargetView != target) {
            dispatchHoverExitIfActive();
        }
        long now = SystemClock.uptimeMillis();
        float lx = (float) (x - offX);
        float ly = (float) (y - offY);
        if (!mHoverActive) {
            mHoverActive = true;
            mHoverTargetView = target;
            mHoverTargetOffsetX = offX;
            mHoverTargetOffsetY = offY;
            MotionEvent enter = obtainMouseMotionEvent(
                    now, now, MotionEvent.ACTION_HOVER_ENTER, lx, ly, buttonState, metaState, 0f, 0f);
            try {
                dispatchGenericPointer(target, enter);
            } finally {
                enter.recycle();
            }
        }
        mHoverLastX = x;
        mHoverLastY = y;
        MotionEvent move = obtainMouseMotionEvent(
                now, now, MotionEvent.ACTION_HOVER_MOVE, lx, ly, buttonState, metaState, 0f, 0f);
        try {
            dispatchGenericPointer(target, move);
            int iconType = resolvePointerIconForHover(target, move, lx, ly);
            updateNativePointerIcon(iconType);
        } finally {
            move.recycle();
        }
    }

    public void dispatchHoverExitIfActive() {
        if (!mHoverActive || mHoverTargetView == null) {
            updateNativePointerIcon(PointerIcon.TYPE_ARROW);
            return;
        }
        View target = mHoverTargetView;
        int offX = mHoverTargetOffsetX;
        int offY = mHoverTargetOffsetY;
        int lx = mHoverLastX;
        int ly = mHoverLastY;
        mHoverActive = false;
        mHoverTargetView = null;
        long now = SystemClock.uptimeMillis();
        MotionEvent exit = obtainMouseMotionEvent(
                now, now, MotionEvent.ACTION_HOVER_EXIT, (float) (lx - offX), (float) (ly - offY), 0, 0, 0f, 0f);
        try {
            dispatchGenericPointer(target, exit);
        } catch (Throwable ignored) {
            // Best-effort hover exit on teardown/window change.
        } finally {
            exit.recycle();
        }
        updateNativePointerIcon(PointerIcon.TYPE_ARROW);
    }

    // Wheel events have no end marker in Android. Include the momentum tail
    // and close the nested scroll after a short pause in the stream.
    private static final int WHEEL_IDLE_MS = 90;
    private static final long WHEEL_BOTTOM_REARM_MS = 500L;
    private static volatile boolean sScrollOffsetInit;
    private static Method sComputeVerticalScrollOffset;
    private float mScrollRemainderX, mScrollRemainderY;
    private long mLastScrollTime;
    private long mScrollGeneration;
    private int mScrollMeta;
    private View mNestedWheelChild;
    private View mWheelWindow;
    private int mWheelX, mWheelY, mWheelCrossAxis;
    private final int[] mWheelConsumed = new int[2];
    private View mWheelBottomTarget;
    private View mWheelBottomWindow;
    private int mWheelBottomX, mWheelBottomY;
    private java.lang.ref.WeakReference<View> mLastSettledBottomView;
    private long mLastSettledBottomTime;
    private boolean mWheelIdleScheduled;
    private final Runnable mEndWheel = this::finishWheelIfIdle;

    private void scheduleWheelIdle(long delayMs) {
        if (mMainHandler == null) return;
        if (mWheelIdleScheduled) mMainHandler.removeCallbacks(mEndWheel);
        mWheelIdleScheduled = true;
        mMainHandler.postDelayed(mEndWheel, Math.max(1L, delayMs));
    }

    private void clearWheelBottomSettle() {
        mWheelBottomTarget = null;
        mWheelBottomWindow = null;
    }

    private void cancelWheelSession() {
        clearWheelBottomSettle();
        if (mMainHandler != null && mWheelIdleScheduled) {
            mMainHandler.removeCallbacks(mEndWheel);
        }
        mWheelIdleScheduled = false;
        finishNestedWheel();
    }

    private void finishWheelIfIdle() {
        mWheelIdleScheduled = false;
        if (mNestedWheelChild == null && mWheelBottomTarget == null) return;
        long remaining = mLastScrollTime + WHEEL_IDLE_MS - SystemClock.uptimeMillis();
        if (remaining > 0) {
            scheduleWheelIdle(remaining);
            return;
        }
        View bottomTarget = mWheelBottomTarget;
        View bottomWindow = mWheelBottomWindow;
        int bx = mWheelBottomX;
        int by = mWheelBottomY;
        clearWheelBottomSettle();
        finishNestedWheel();
        if (bottomTarget != null && bottomWindow != null) {
            settleWheelAtBottom(bottomTarget, bottomWindow, bx, by);
        }
    }

    private void finishNestedWheel() {
        View child = mNestedWheelChild;
        if (child == null) return;
        mNestedWheelChild = null;
        mWheelWindow = null;
        mWheelCrossAxis = 0;
        if (mWheelBottomTarget == null && mMainHandler != null && mWheelIdleScheduled) {
            mMainHandler.removeCallbacks(mEndWheel);
            mWheelIdleScheduled = false;
        }
        child.stopNestedScroll();
    }

    private static int verticalScrollOffset(View view) {
        if (!sScrollOffsetInit) {
            try {
                Method m = View.class.getDeclaredMethod("computeVerticalScrollOffset");
                m.setAccessible(true);
                sComputeVerticalScrollOffset = m;
            } catch (Throwable ignored) {
                sComputeVerticalScrollOffset = null;
            }
            sScrollOffsetInit = true;
        }
        Method m = sComputeVerticalScrollOffset;
        if (m == null) return -1;
        try {
            Object result = m.invoke(view);
            return result instanceof Integer ? (Integer) result : -1;
        } catch (Throwable ignored) {
            return -1;
        }
    }

    private static View findVerticalScrollTarget(View root, int x, int y) {
        for (View v = findDeepestVisibleViewAt(root, x, y); v != null;
                v = v.getParent() instanceof View ? (View) v.getParent() : null) {
            if (v instanceof android.webkit.WebView
                    || v instanceof android.view.SurfaceView
                    || v instanceof android.view.TextureView
                    || isWidget(v, "androidx.compose.ui.platform.AndroidComposeView")) {
                return null;
            }
            if (v.canScrollVertically(1) || v.canScrollVertically(-1)) {
                return v;
            }
        }
        return null;
    }

    private static void dispatchSyntheticTouch(View windowRoot, long downTime, long eventTime,
                                               int action, float x, float y) {
        MotionEvent ev = obtainFingerMotionEvent(downTime, eventTime, action, x, y);
        try {
            windowRoot.dispatchTouchEvent(ev);
        } finally {
            ev.recycle();
        }
    }

    // Many Android feed adapters trigger bottom pagination on RecyclerView's
    // SCROLL_STATE_DRAGGING -> SCROLL_STATE_IDLE transition or touch overscroll,
    // neither of which fires for ACTION_SCROLL. Emit a zero-velocity drag crossing
    // touchSlop once a downward wheel stream settles at the bottom boundary.
    private void settleWheelAtBottom(View scrollTarget, View windowRoot, int lx, int ly) {
        if (!mActive || mTouchActive || mInputQueue != null || mDecorView == null) return;
        if (!windowRoot.isAttachedToWindow() || !windowRoot.isShown()) return;
        if (!scrollTarget.isAttachedToWindow() || !scrollTarget.isShown()) return;
        if (scrollTarget.canScrollVertically(1) || !scrollTarget.canScrollVertically(-1)) return;

        int[] winLoc = new int[2];
        int[] viewLoc = new int[2];
        windowRoot.getLocationInWindow(winLoc);
        scrollTarget.getLocationInWindow(viewLoc);
        int relLeft = viewLoc[0] - winLoc[0];
        int relTop = viewLoc[1] - winLoc[1];
        int left = Math.max(0, relLeft);
        int top = Math.max(0, relTop);
        int right = Math.min(windowRoot.getWidth(), relLeft + scrollTarget.getWidth());
        int bottom = Math.min(windowRoot.getHeight(), relTop + scrollTarget.getHeight());
        int slop = ViewConfiguration.get(mContext).getScaledTouchSlop();
        int interceptDist = Math.max(slop + 2, 12);
        int dragDist = interceptDist + 4;
        if (right - left <= 2 || bottom - top <= dragDist + 4) return;

        float startX = Math.max(left + 1, Math.min(right - 1, lx));
        float startY = Math.max(top + dragDist + 2, Math.min(bottom - 2, ly));
        if (findVerticalScrollTarget(windowRoot, Math.round(startX), Math.round(startY)) != scrollTarget) {
            startX = (left + right) * 0.5f;
            startY = Math.max(top + dragDist + 2, (top + bottom) * 0.5f);
            if (findVerticalScrollTarget(windowRoot, Math.round(startX), Math.round(startY)) != scrollTarget) {
                return;
            }
        }
        float midY = startY - interceptDist;
        float endY = startY - dragDist;

        long now = SystemClock.uptimeMillis();
        if (now < 150L) return;
        mLastSettledBottomView = new java.lang.ref.WeakReference<>(scrollTarget);
        mLastSettledBottomTime = now;

        // Cross touchSlop on MOVE #1 so the scrollable container intercepts and cancels
        // any child press, deliver a 4px touch drag on MOVE #2 for TYPE_TOUCH nested
        // scroll listeners, then hold stationary across VelocityTracker's 100ms horizon
        // so ACTION_UP settles to SCROLL_STATE_IDLE with zero fling velocity.
        long downTime = now - 150L;
        boolean downSent = false;
        try {
            dispatchSyntheticTouch(windowRoot, downTime, downTime, MotionEvent.ACTION_DOWN, startX, startY);
            downSent = true;
            dispatchSyntheticTouch(windowRoot, downTime, downTime + 16L, MotionEvent.ACTION_MOVE, startX, midY);
            dispatchSyntheticTouch(windowRoot, downTime, downTime + 32L, MotionEvent.ACTION_MOVE, startX, endY);
            dispatchSyntheticTouch(windowRoot, downTime, now - 16L, MotionEvent.ACTION_MOVE, startX, endY);
            dispatchSyntheticTouch(windowRoot, downTime, now, MotionEvent.ACTION_UP, startX, endY);
            downSent = false;
        } catch (Throwable t) {
            if (downSent) {
                try {
                    dispatchSyntheticTouch(windowRoot, downTime, SystemClock.uptimeMillis(),
                            MotionEvent.ACTION_CANCEL, startX, endY);
                } catch (Throwable ignored) {
                    // Best-effort cleanup if app touch handling threw.
                }
            }
            throw t;
        }
        mDirty = true;
        scheduleTraversals();
    }

    // AndroidX classes belong to the APK's class loader.
    private static boolean isWidget(View view, String name) {
        for (Class<?> c = view.getClass(); c != View.class; c = c.getSuperclass()) {
            if (name.equals(c.getName())) return true;
        }
        return false;
    }

    private static View coordinatedList(View root, int x, int y) {
        View list = null;
        for (View v = findDeepestVisibleViewAt(root, x, y); v != null;
                v = v.getParent() instanceof View ? (View) v.getParent() : null) {
            if (list == null) {
                // Do not take a wheel gesture away from an embedded scrollable view.
                if (!v.canScrollVertically(1) && !v.canScrollVertically(-1)) continue;
                if (!v.isNestedScrollingEnabled()
                        || !isWidget(v, "androidx.recyclerview.widget.RecyclerView")) return null;
                list = v;
            } else if (isWidget(v, "androidx.coordinatorlayout.widget.CoordinatorLayout")) {
                return list;
            }
        }
        return null;
    }

    // RecyclerView ends its non-touch nested scroll after each ACTION_SCROLL.
    // A snapping app bar then settles between wheel samples. Keep one nested
    // scroll open and let the parent consume its share before scrolling the list.
    private boolean scrollCoordinatedList(View root, int x, int y, int dx, int dy, int meta) {
        if (mTouchActive || meta != 0 || mMainHandler == null || mInputQueue != null) {
            finishNestedWheel();
            return false;
        }
        View list = mNestedWheelChild;
        if (list != null && (root != mWheelWindow || !list.isShown() || !list.hasNestedScrollingParent()
                || ((x != mWheelX || y != mWheelY) && coordinatedList(root, x, y) != list))) {
            finishNestedWheel();
            list = null;
        }
        if (list == null) {
            if (Math.abs(dy) <= Math.abs(dx)) return false;
            list = coordinatedList(root, x, y);
            if (list == null || list.hasNestedScrollingParent()
                    || !list.startNestedScroll(View.SCROLL_AXIS_VERTICAL)) return false;
            mNestedWheelChild = list;
            mWheelWindow = root;
            scheduleWheelIdle(WHEEL_IDLE_MS);
        } else if (Math.abs(dx) > Math.abs(dy)) {
            // A small diagonal sample must not stop and re-snap the app bar.
            mWheelCrossAxis += dx;
            if (Math.abs(mWheelCrossAxis) > ViewConfiguration.get(mContext).getScaledTouchSlop()) {
                finishNestedWheel();
                return false;
            }
        } else {
            mWheelCrossAxis = 0;
        }
        mWheelX = x;
        mWheelY = y;
        if (dy == 0) return true;
        mWheelConsumed[0] = mWheelConsumed[1] = 0;
        list.dispatchNestedPreScroll(0, dy, mWheelConsumed, null);
        int rest = dy - mWheelConsumed[1];
        int consumed = 0;
        if (rest != 0 && list.canScrollVertically(rest)) {
            int before = verticalScrollOffset(list);
            list.scrollBy(0, rest);
            if (list.canScrollVertically(rest)) {
                consumed = rest;
            } else {
                int after = verticalScrollOffset(list);
                if (before >= 0 && after >= 0) {
                    int delta = after - before;
                    consumed = rest > 0 ? Math.max(0, Math.min(rest, delta))
                            : Math.min(0, Math.max(rest, delta));
                } else {
                    consumed = rest;
                }
            }
        }
        int unconsumed = rest - consumed;
        if (consumed != 0 || unconsumed != 0) {
            list.dispatchNestedScroll(0, consumed, 0, unconsumed, null);
        }
        return true;
    }

    // Keep subpixel motion until it is visible. RecyclerView truncates axis * factor
    // to int, whereas ScrollView rounds it. Feed both the same whole-pixel distance.
    private static float scrollAxis(int pixels, float factor) {
        float axis = pixels / Math.max(1f, factor);
        if ((int) (axis * factor) == pixels) return axis;
        return Math.nextAfter(axis, pixels < 0 ? Double.NEGATIVE_INFINITY : Double.POSITIVE_INFINITY);
    }

    public void dispatchScrollPixels(int x, int y, float dx, float dy, int metaState, long inputSeq) {
        if (!mActive || mDecorView == null) return;
        long now = SystemClock.uptimeMillis();
        if (now - mLastScrollTime > WHEEL_IDLE_MS || mScrollGeneration != mRootGeneration
                || mScrollMeta != metaState) {
            cancelWheelSession();
            mScrollRemainderX = mScrollRemainderY = 0;
        }
        mLastScrollTime = now;
        mScrollGeneration = mRootGeneration;
        mScrollMeta = metaState;
        mScrollRemainderX += dx;
        mScrollRemainderY += dy;
        int px = Math.round(mScrollRemainderX);
        int py = Math.round(mScrollRemainderY);
        if (px == 0 && py == 0) return;
        mScrollRemainderX -= px;
        mScrollRemainderY -= py;

        WindowFrame window = pointerWindow(x, y, false);
        View target = window.rootView;
        if (target == null) return;
        syncPendingInputSeq(inputSeq);
        int lx = x - window.left;
        int ly = y - window.top;
        int scrollDy = -py;
        View scrollTarget = null;
        if (mWheelBottomWindow != null && target != mWheelBottomWindow) {
            clearWheelBottomSettle();
        }
        if (mTouchActive || metaState != 0 || mMainHandler == null
                || mInputQueue != null || window.inputReceiver != null) {
            clearWheelBottomSettle();
        } else if (scrollDy < 0) {
            clearWheelBottomSettle();
            mLastSettledBottomView = null;
        } else if (scrollDy > 0 && Math.abs(py) >= Math.abs(px)) {
            scrollTarget = findVerticalScrollTarget(target, lx, ly);
            if (scrollTarget == null) {
                clearWheelBottomSettle();
            }
        }
        ViewConfiguration config = ViewConfiguration.get(mContext);
        MotionEvent scroll = obtainMouseMotionEvent(
                now, now, MotionEvent.ACTION_SCROLL, lx, ly, 0, metaState,
                scrollAxis(px, config.getScaledHorizontalScrollFactor()),
                scrollAxis(py, config.getScaledVerticalScrollFactor()));
        boolean surfaceHandled = false;
        try {
            // RecyclerView can move content and still return false. Never follow
            // an unhandled wheel event with a second, synthetic touch gesture.
            surfaceHandled = dispatchSurfaceInput(target, scroll);
            if (surfaceHandled
                    || scrollCoordinatedList(target, lx, ly, px, scrollDy, metaState)
                    || dispatchGenericMotion(target, scroll)) {
                mDirty = true;
            }
        } finally {
            scroll.recycle();
        }
        if (surfaceHandled) {
            clearWheelBottomSettle();
        } else if (scrollTarget != null && scrollTarget.isShown()) {
            if (scrollTarget.canScrollVertically(1)) {
                if (mWheelBottomTarget == scrollTarget) clearWheelBottomSettle();
                if (mLastSettledBottomView != null && mLastSettledBottomView.get() == scrollTarget) {
                    mLastSettledBottomView = null;
                }
            } else if (scrollTarget.canScrollVertically(-1)) {
                View lastSettled = mLastSettledBottomView != null ? mLastSettledBottomView.get() : null;
                if (lastSettled != scrollTarget
                        || (now - mLastSettledBottomTime) >= WHEEL_BOTTOM_REARM_MS) {
                    mWheelBottomTarget = scrollTarget;
                    mWheelBottomWindow = target;
                    mWheelBottomX = lx;
                    mWheelBottomY = ly;
                    scheduleWheelIdle(WHEEL_IDLE_MS);
                }
            }
        }
    }

    /**
     * Dispatches secondary/middle/side mouse buttons via SOURCE_MOUSE ACTION_BUTTON_PRESS/RELEASE.
     * Falls back to KEYCODE_BACK for unhandled secondary/X1 clicks and KEYCODE_FORWARD for X2.
     */
    public void dispatchMouseButton(int action,
                                    int androidButton,
                                    int x,
                                    int y,
                                    int buttonState,
                                    int metaState,
                                    long inputSeq) {
        if (inputSeq > mPendingInputSeq) {
            mPendingInputSeq = inputSeq;
        }
        if (!mActive || mDecorView == null) return;
        WindowFrame window = pointerWindow(x, y, false);
        View target = window.rootView;
        int offX = window.left;
        int offY = window.top;
        if (target == null) return;
        final boolean isPress = (action == 0);
        if (!isPress && (mConsumedButtonsMask & androidButton) == 0) {
            // Matching press was routed to fallback navigation (e.g. Back); drop stray release.
            return;
        }
        if (isPress) cancelWheelSession();
        long now = SystemClock.uptimeMillis();
        float lx = (float) (x - offX);
        float ly = (float) (y - offY);
        int motionAction = isPress ? MotionEvent.ACTION_BUTTON_PRESS : MotionEvent.ACTION_BUTTON_RELEASE;
        MotionEvent ev = obtainMouseMotionEvent(now, now, motionAction, lx, ly, buttonState, metaState, 0f, 0f);
        setMotionActionButton(ev, androidButton);
        boolean handled;
        try {
            handled = dispatchGenericPointer(target, ev);
        } finally {
            ev.recycle();
        }
        if (isPress && !handled && androidButton == MotionEvent.BUTTON_SECONDARY) {
            View hit = findDeepestVisibleViewAt(target, lx, ly);
            while (hit != null && !handled) {
                if (hit.isContextClickable()) {
                    try {
                        handled = hit.performContextClick(lx, ly);
                    } catch (Throwable ignored) {
                        handled = false;
                    }
                }
                ViewParent p = hit.getParent();
                hit = (p instanceof View) ? (View) p : null;
            }
        }
        if (isPress) {
            if (handled) {
                mConsumedButtonsMask |= androidButton;
                mDirty = true;
            } else if (androidButton == MotionEvent.BUTTON_SECONDARY || androidButton == MotionEvent.BUTTON_BACK) {
                dispatchKey(KeyEvent.KEYCODE_BACK, inputSeq);
            } else if (androidButton == MotionEvent.BUTTON_FORWARD) {
                dispatchKey(KeyEvent.KEYCODE_FORWARD, inputSeq);
            }
        } else {
            mConsumedButtonsMask &= ~androidButton;
            if (handled) {
                mDirty = true;
            }
        }
    }

    /**
     * Dispatches genuine 2-finger multi-touch streams (ACTION_DOWN + ACTION_POINTER_DOWN ->
     * ACTION_MOVE(2) -> ACTION_POINTER_UP + ACTION_UP / ACTION_CANCEL) for desktop Ctrl+Drag
     * and Ctrl+Wheel pinch-to-zoom / rotation gestures.
     */
    public void dispatchMultiTouchEvent(int action,
                                        int x0,
                                        int y0,
                                        int x1,
                                        int y1,
                                        int metaState,
                                        long inputSeq) {
        if (inputSeq > mPendingInputSeq) {
            mPendingInputSeq = inputSeq;
        }
        if (!mActive || mDecorView == null) return;
        if (action == 0 /* MULTI_DOWN */) {
            cancelWheelSession();
            dispatchHoverExitIfActive();
            if (mTouchActive) {
                dispatchTouchCancel(inputSeq);
            }
            WindowFrame window = pointerWindow(x0, y0, true);
            View target = window.rootView;
            int offX = window.left;
            int offY = window.top;
            long now = SystemClock.uptimeMillis();
            mTouchActive = true;
            mMultiTouchActive = true;
            mTouchDownTimeMs = now;
            mTouchLastEventTimeMs = now;
            mTouchTargetView = target;
            mTouchTargetOffsetX = offX;
            mTouchTargetOffsetY = offY;
            mTouchLastX = x0;
            mTouchLastY = y0;
            mTouchLastX1 = x1;
            mTouchLastY1 = y1;

            MotionEvent down0 = obtainFingerMotionEvent(
                    mTouchDownTimeMs, now, MotionEvent.ACTION_DOWN, (float) (x0 - offX), (float) (y0 - offY));
            try {
                dispatchPointer(target, down0);
            } finally {
                down0.recycle();
            }
            long t1 = now + 1L;
            mTouchLastEventTimeMs = t1;
            MotionEvent down1 = obtainTwoFingerMotionEvent(
                    mTouchDownTimeMs,
                    t1,
                    MotionEvent.ACTION_POINTER_DOWN | (1 << MotionEvent.ACTION_POINTER_INDEX_SHIFT),
                    (float) (x0 - offX),
                    (float) (y0 - offY),
                    (float) (x1 - offX),
                    (float) (y1 - offY),
                    metaState);
            try {
                dispatchPointer(target, down1);
            } finally {
                down1.recycle();
            }
            mDirty = true;
            return;
        }
        if (!mTouchActive || mTouchTargetView == null) return;
        View target = mTouchTargetView;
        int offX = mTouchTargetOffsetX;
        int offY = mTouchTargetOffsetY;
        long now = Math.max(SystemClock.uptimeMillis(), mTouchLastEventTimeMs + 1L);
        mTouchLastEventTimeMs = now;
        if (action == 1 /* MULTI_MOVE */) {
            mTouchLastX = x0;
            mTouchLastY = y0;
            mTouchLastX1 = x1;
            mTouchLastY1 = y1;
            MotionEvent move = obtainTwoFingerMotionEvent(
                    mTouchDownTimeMs, now, MotionEvent.ACTION_MOVE,
                    (float) (x0 - offX), (float) (y0 - offY),
                    (float) (x1 - offX), (float) (y1 - offY),
                    metaState);
            try {
                dispatchPointer(target, move);
            } finally {
                move.recycle();
            }
            mDirty = true;
        } else if (action == 2 /* MULTI_UP */) {
            mTouchActive = false;
            mMultiTouchActive = false;
            mTouchTargetView = null;
            MotionEvent up1 = obtainTwoFingerMotionEvent(
                    mTouchDownTimeMs,
                    now,
                    MotionEvent.ACTION_POINTER_UP | (1 << MotionEvent.ACTION_POINTER_INDEX_SHIFT),
                    (float) (x0 - offX),
                    (float) (y0 - offY),
                    (float) (x1 - offX),
                    (float) (y1 - offY),
                    metaState);
            try {
                dispatchPointer(target, up1);
            } finally {
                up1.recycle();
            }
            MotionEvent up0 = obtainFingerMotionEvent(
                    mTouchDownTimeMs, now + 1L, MotionEvent.ACTION_UP, (float) (x0 - offX), (float) (y0 - offY));
            try {
                dispatchPointer(target, up0);
            } finally {
                up0.recycle();
            }
            mDirty = true;
        } else {
            dispatchTouchCancel(inputSeq);
        }
    }

    private boolean dispatchSurfaceInput(View target, android.view.InputEvent event) {
        WindowFrame frame = mMainWindow;
        if (target != mDecorView) {
            frame = null;
            for (WindowFrame other : mOverlays) if (other.rootView == target) frame = other;
        }
        return frame != null && frame.inputReceiver != null && frame.inputReceiver.dispatch(event);
    }

    private boolean dispatchGenericPointer(View target, MotionEvent event) {
        return dispatchSurfaceInput(target, event) || dispatchGenericMotion(target, event);
    }

    private boolean dispatchGenericMotion(View target, MotionEvent event) {
        if (target != mDecorView || mInputQueue == null) return target.dispatchGenericMotionEvent(event);
        mInputQueue.send(event, true);
        return true;
    }

    private void dispatchPointer(View target, MotionEvent event) {
        if (dispatchSurfaceInput(target, event)) return;
        if (target == mDecorView && mInputQueue != null) mInputQueue.send(event, false);
        else target.dispatchTouchEvent(event);
    }

    private boolean dispatchKeyToWindow(View target, KeyEvent event) {
        if (dispatchSurfaceInput(target, event)) return true;
        if (target != mDecorView || mInputQueue == null) return target.dispatchKeyEvent(event);
        mInputQueue.send(event, false);
        return true;
    }

    public void dispatchTouchDown(int x, int y, long inputSeq) {
        if (!mActive) return;
        cancelWheelSession();
        if (inputSeq > mPendingInputSeq) {
            mPendingInputSeq = inputSeq;
        }
        invalidateCustomEditor();
        dispatchHoverExitIfActive();
        if (mTouchActive) {
            dispatchTouchCancel(inputSeq);
        }
        WindowFrame window = pointerWindow(x, y, true);
        View target = window.rootView;
        int offX = window.left;
        int offY = window.top;
        long now = SystemClock.uptimeMillis();
        mTouchActive = true;
        mMultiTouchActive = false;
        mTouchDownTimeMs = now;
        mTouchLastEventTimeMs = now;
        mTouchTargetView = target;
        mTouchTargetOffsetX = offX;
        mTouchTargetOffsetY = offY;
        mTouchLastX = x;
        mTouchLastY = y;

        MotionEvent down = obtainFingerMotionEvent(
                mTouchDownTimeMs, now, MotionEvent.ACTION_DOWN, (float) (x - offX), (float) (y - offY));
        try {
            dispatchPointer(target, down);
        } finally {
            down.recycle();
        }
        mDirty = true;
    }

    public void dispatchTouchMove(int x, int y, long inputSeq) {
        if (inputSeq > mPendingInputSeq) {
            mPendingInputSeq = inputSeq;
        }
        if (!mTouchActive || mTouchTargetView == null) {
            return;
        }
        long now = Math.max(SystemClock.uptimeMillis(), mTouchLastEventTimeMs + 1L);
        mTouchLastEventTimeMs = now;
        mTouchLastX = x;
        mTouchLastY = y;

        MotionEvent move = obtainFingerMotionEvent(
                mTouchDownTimeMs,
                now,
                MotionEvent.ACTION_MOVE,
                (float) (x - mTouchTargetOffsetX),
                (float) (y - mTouchTargetOffsetY));
        try {
            dispatchPointer(mTouchTargetView, move);
        } finally {
            move.recycle();
        }
        mDirty = true;
    }

    public void dispatchTouchUp(int x, int y, long inputSeq) {
        if (inputSeq > mPendingInputSeq) {
            mPendingInputSeq = inputSeq;
        }
        if (!mTouchActive || mTouchTargetView == null) {
            return;
        }
        long now = Math.max(SystemClock.uptimeMillis(), mTouchLastEventTimeMs + 1L);
        mTouchLastEventTimeMs = now;
        mTouchLastX = x;
        mTouchLastY = y;

        View target = mTouchTargetView;
        int offX = mTouchTargetOffsetX;
        int offY = mTouchTargetOffsetY;
        mTouchActive = false;
        mTouchTargetView = null;

        MotionEvent up = obtainFingerMotionEvent(
                mTouchDownTimeMs, now, MotionEvent.ACTION_UP, (float) (x - offX), (float) (y - offY));
        try {
            dispatchPointer(target, up);
        } finally {
            up.recycle();
        }
        reportFocusedImeRect(target.findFocus());
        mDirty = true;
    }

    public void dispatchTouchCancel(long inputSeq) {
        if (inputSeq > mPendingInputSeq) {
            mPendingInputSeq = inputSeq;
        }
        if (!mTouchActive || mTouchTargetView == null) {
            return;
        }
        long now = Math.max(SystemClock.uptimeMillis(), mTouchLastEventTimeMs + 1L);
        View target = mTouchTargetView;
        int offX = mTouchTargetOffsetX;
        int offY = mTouchTargetOffsetY;
        int lx = mTouchLastX;
        int ly = mTouchLastY;
        int lx1 = mTouchLastX1;
        int ly1 = mTouchLastY1;
        boolean wasMulti = mMultiTouchActive;
        mTouchActive = false;
        mMultiTouchActive = false;
        mTouchTargetView = null;

        MotionEvent cancel = wasMulti
                ? obtainTwoFingerMotionEvent(
                        mTouchDownTimeMs, now, MotionEvent.ACTION_CANCEL,
                        (float) (lx - offX), (float) (ly - offY),
                        (float) (lx1 - offX), (float) (ly1 - offY), 0)
                : obtainFingerMotionEvent(
                        mTouchDownTimeMs, now, MotionEvent.ACTION_CANCEL, (float) (lx - offX), (float) (ly - offY));
        try {
            dispatchPointer(target, cancel);
        } finally {
            cancel.recycle();
        }
        mDirty = true;
    }

    public void dispatchTouch(int x, int y, long inputSeq) {
        dispatchTouchDown(x, y, inputSeq);
        mTouchLastEventTimeMs = mTouchDownTimeMs + 19L;
        dispatchTouchUp(x, y, inputSeq);
    }

    private boolean dispatchBackCallback() {
        Object dispatcher = mFocusedWindow != null ? mFocusedWindow.backDispatcher : null;
        if (dispatcher == null) return false;
        try {
            Class<?> type = dispatcher.getClass();
            if (!(Boolean) type.getMethod("isOnBackInvokedCallbackEnabled").invoke(dispatcher)) {
                return false;
            }
            Object callback = type.getMethod("getTopCallback").invoke(dispatcher);
            if (callback == null) return false;
            type.getMethod("onBackInvoked", android.window.OnBackInvokedCallback.class)
                    .invoke(dispatcher, callback);
            return true;
        } catch (java.lang.reflect.InvocationTargetException e) {
            throw new IllegalStateException("Back callback failed", e.getCause());
        } catch (ReflectiveOperationException e) {
            return false;
        }
    }

    private static Object extractBackDispatcherFromAttachInfo(Object attachInfo) {
        if (attachInfo == null) return null;
        try {
            Field vriField = attachInfo.getClass().getDeclaredField("mViewRootImpl");
            vriField.setAccessible(true);
            Object vri = vriField.get(attachInfo);
            if (vri == null) return null;
            Field bdField = vri.getClass().getDeclaredField("mOnBackInvokedDispatcher");
            bdField.setAccessible(true);
            return bdField.get(vri);
        } catch (Throwable ignored) {
            return null;
        }
    }

    public void dispatchKey(int keyCode, long inputSeq) {
        dispatchKeyEvent(KeyEvent.ACTION_DOWN, keyCode, 0, 0, true, inputSeq);
        dispatchKeyEvent(KeyEvent.ACTION_UP, keyCode, 0, 0, true, inputSeq);
    }

    /**
     * Split keyboard dispatch supporting authentic KEY_DOWN / KEY_UP, held key repeat counts,
     * metaState modifiers (Ctrl/Shift/Alt/Meta), standard EditText shortcuts (Ctrl+A/C/V/X),
     * and desktop separation from SDL_EVENT_TEXT_INPUT (allowAsciiFallback=false).
     */
    public void dispatchKeyEvent(int action,
                                 int keyCode,
                                 int metaState,
                                 int repeatCount,
                                 boolean allowAsciiFallback,
                                 long inputSeq) {
        if (inputSeq > mPendingInputSeq) {
            mPendingInputSeq = inputSeq;
        }
        if (!mActive || mDecorView == null) return;
        View target = mFocusedWindow != null ? mFocusedWindow.rootView : mDecorView;
        if (target == null) return;
        long now = SystemClock.uptimeMillis();
        int normAction = (action == KeyEvent.ACTION_UP) ? KeyEvent.ACTION_UP : KeyEvent.ACTION_DOWN;

        if (normAction == KeyEvent.ACTION_DOWN &&
                (keyCode == KeyEvent.KEYCODE_BACK || keyCode == KeyEvent.KEYCODE_TAB)) {
            invalidateCustomEditor();
        }
        if (keyCode == KeyEvent.KEYCODE_BACK) {
            if (normAction == KeyEvent.ACTION_DOWN) {
                if (repeatCount == 0 && dispatchBackCallback()) {
                    mBackConsumedOnDown = true;
                    mDirty = true;
                    return;
                }
                mBackConsumedOnDown = false;
            } else if (mBackConsumedOnDown) {
                mBackConsumedOnDown = false;
                return;
            }
        }

        if (keyCode == KeyEvent.KEYCODE_DEL) {
            if (normAction == KeyEvent.ACTION_DOWN) {
                mImeDeleteConsumed = KeyEvent.metaStateHasNoModifiers(metaState)
                        && deleteFromCustomEditor(target.findFocus());
                if (mImeDeleteConsumed) {
                    mDirty = true;
                    return;
                }
            } else if (mImeDeleteConsumed) {
                mImeDeleteConsumed = false;
                return;
            }
        }

        long downTime;
        if (normAction == KeyEvent.ACTION_DOWN) {
            if (repeatCount == 0 || !mKeyDownTimes.containsKey(keyCode)) {
                mKeyDownTimes.put(keyCode, now);
                downTime = now;
            } else {
                downTime = mKeyDownTimes.get(keyCode);
            }
        } else {
            Long recorded = mKeyDownTimes.remove(keyCode);
            downTime = recorded != null ? recorded : now;
            if (now < downTime) now = downTime;
        }

        KeyEvent ev = new KeyEvent(
                downTime,
                now,
                normAction,
                keyCode,
                Math.max(0, repeatCount),
                metaState,
                KeyCharacterMap.VIRTUAL_KEYBOARD,
                0,
                KeyEvent.FLAG_FROM_SYSTEM,
                InputDevice.SOURCE_KEYBOARD);
        boolean handled = dispatchKeyToWindow(target, ev);

        // With an empty KeyCharacterMap (keyboardType=UNKNOWN), TextKeyListener returns
        // NullKeyListener, so EditText never updates MetaKeyKeyListener's Shift span used by
        // ArrowKeyMovementMethod.isSelecting(). Bridge Shift modifier transitions cleanly so
        // Shift+Arrow / Shift+Home / Shift+End text selection works natively in EditText.
        if (keyCode == KeyEvent.KEYCODE_SHIFT_LEFT || keyCode == KeyEvent.KEYCODE_SHIFT_RIGHT) {
            View focusedMod = target.findFocus();
            if (focusedMod instanceof EditText) {
                EditText et = (EditText) focusedMod;
                Editable ed = et.getText();
                if (ed != null) {
                    android.text.method.KeyListener kl =
                            android.text.method.QwertyKeyListener.getInstanceForFullKeyboard();
                    if (normAction == KeyEvent.ACTION_DOWN) {
                        kl.onKeyDown(et, ed, keyCode, ev);
                    } else {
                        kl.onKeyUp(et, ed, keyCode, ev);
                    }
                }
            }
        }

        if (normAction == KeyEvent.ACTION_DOWN && !handled && (metaState & KeyEvent.META_CTRL_ON) != 0) {
            handled = target.dispatchKeyShortcutEvent(ev);
        }

        if (normAction == KeyEvent.ACTION_DOWN && !handled) {
            View focused = target.findFocus();
            boolean ctrl = (metaState & KeyEvent.META_CTRL_ON) != 0;
            boolean shift = (metaState & KeyEvent.META_SHIFT_ON) != 0;
            if (focused instanceof EditText) {
                EditText et = (EditText) focused;
                Editable ed = et.getText();
                if (ctrl) {
                    if (keyCode == KeyEvent.KEYCODE_A) {
                        et.selectAll();
                    } else if (keyCode == KeyEvent.KEYCODE_C) {
                        et.onTextContextMenuItem(android.R.id.copy);
                    } else if (keyCode == KeyEvent.KEYCODE_X) {
                        et.onTextContextMenuItem(android.R.id.cut);
                    } else if (keyCode == KeyEvent.KEYCODE_V) {
                        et.onTextContextMenuItem(android.R.id.paste);
                    } else if (keyCode == KeyEvent.KEYCODE_Z) {
                        try {
                            et.onTextContextMenuItem(android.R.id.undo);
                        } catch (Throwable ignored) {
                            // Optional undo support.
                        }
                    }
                } else if (ed != null) {
                    if (keyCode == KeyEvent.KEYCODE_DEL) {
                        int selStart = Math.max(0, et.getSelectionStart());
                        int selEnd = Math.max(0, et.getSelectionEnd());
                        if (selEnd != selStart) {
                            ed.delete(Math.min(selStart, selEnd), Math.max(selStart, selEnd));
                        } else if (selStart > 0) {
                            ed.delete(selStart - 1, selStart);
                        }
                    } else if (keyCode == KeyEvent.KEYCODE_FORWARD_DEL) {
                        int selStart = Math.max(0, et.getSelectionStart());
                        int selEnd = Math.max(0, et.getSelectionEnd());
                        if (selEnd != selStart) {
                            ed.delete(Math.min(selStart, selEnd), Math.max(selStart, selEnd));
                        } else if (selStart < ed.length()) {
                            ed.delete(selStart, selStart + 1);
                        }
                    } else if (keyCode == KeyEvent.KEYCODE_DPAD_LEFT
                            || keyCode == KeyEvent.KEYCODE_DPAD_RIGHT
                            || keyCode == KeyEvent.KEYCODE_MOVE_HOME
                            || keyCode == KeyEvent.KEYCODE_MOVE_END) {
                        moveEditTextCaret(et, keyCode, shift);
                    } else if (allowAsciiFallback) {
                        char ch = asciiForKeyCode(keyCode);
                        if (ch != 0) {
                            insertTextIntoEditText(et, String.valueOf(ch));
                        }
                    }
                }
            } else if (keyCode == KeyEvent.KEYCODE_BACK && repeatCount == 0 && target == mDecorView && mActivity != null) {
                @SuppressWarnings("deprecation")
                Runnable back = mActivity::onBackPressed;
                back.run();
                mBackConsumedOnDown = true;
            }
        }
        reportFocusedImeRect(target.findFocus());
        mDirty = true;
    }

    private static void moveEditTextCaret(EditText et, int keyCode, boolean extendSelection) {
        Editable ed = et.getText();
        if (ed == null) return;
        int len = ed.length();
        int start = Math.max(0, Math.min(len, et.getSelectionStart()));
        int end = Math.max(0, Math.min(len, et.getSelectionEnd()));
        int nextPos = end;
        if (keyCode == KeyEvent.KEYCODE_DPAD_LEFT) {
            nextPos = Math.max(0, end - 1);
        } else if (keyCode == KeyEvent.KEYCODE_DPAD_RIGHT) {
            nextPos = Math.min(len, end + 1);
        } else if (keyCode == KeyEvent.KEYCODE_MOVE_HOME) {
            nextPos = 0;
        } else if (keyCode == KeyEvent.KEYCODE_MOVE_END) {
            nextPos = len;
        }
        if (extendSelection) {
            et.setSelection(start, nextPos);
        } else {
            et.setSelection(nextPos);
        }
    }

    private InputConnection obtainInputConnection(View host) {
        if (host == null) return null;
        if (host == mImeFocusedView && mImeConnection != null) {
            return mImeConnection;
        }
        try {
            EditorInfo ei = new EditorInfo();
            InputConnection ic = host.onCreateInputConnection(ei);
            mImeFocusedView = host;
            mImeConnection = ic;
            mImeEditorInfo = ic != null ? ei : null;
            return ic;
        } catch (Throwable ignored) {
            mImeFocusedView = null;
            mImeConnection = null;
            mImeEditorInfo = null;
            return null;
        }
    }

    // Keep plain Backspace ordered with SDL text commits. A custom editor may
    // process hardware keys asynchronously, after subsequent commits have landed.
    private boolean deleteFromCustomEditor(View focused) {
        InputConnection ic = mImeConnection;
        if (ic == null || focused == null || focused != mImeFocusedView
                || focused instanceof EditText || mImeComposingActive) return false;
        try {
            CharSequence selection = ic.getSelectedText(0);
            if (selection != null && selection.length() > 0) return ic.commitText("", 1);
            CharSequence before = ic.getTextBeforeCursor(2, 0);
            if (before == null || before.length() == 0) return false;
            return ic.deleteSurroundingTextInCodePoints(1, 0);
        } catch (Throwable ignored) {
            return false;
        }
    }

    private void releaseImeConnection() {
        InputConnection old = mImeConnection;
        mImeFocusedView = null;
        mImeConnection = null;
        mImeEditorInfo = null;
        mImeComposingActive = false;
        if (old != null) {
            try {
                old.closeConnection();
            } catch (Throwable ignored) {
                // Best effort when an editor has already detached.
            }
        }
    }

    // A single custom View can host multiple editors without a View focus change.
    // Reconnect after navigation, but keep a live preedit on its original connection.
    private void invalidateCustomEditor() {
        if (!mImeComposingActive && mImeConnection != null && !(mImeFocusedView instanceof EditText)) {
            releaseImeConnection();
        }
    }

    private void clearImeConnectionAndRect() {
        releaseImeConnection();
        reportImeRectToNative(0, 0, 0, 0);
    }

    private void reportFocusedImeRect(View focused) {
        if (!mActive || (focused != null && !focused.hasWindowFocus())) return;
        if (focused == null || focused.getVisibility() != View.VISIBLE
                || !(focused instanceof EditText || focused.onCheckIsTextEditor())) {
            reportImeRectToNative(0, 0, 0, 0);
            return;
        }
        int[] loc = new int[2];
        focused.getLocationOnScreen(loc);
        int l = Math.max(0, loc[0]);
        int t = Math.max(0, loc[1]);
        int r = Math.max(l, loc[0] + focused.getWidth());
        int b = Math.max(t, loc[1] + focused.getHeight());
        reportImeRectToNative(l, t, r, b);
    }

    private void reportImeRectToNative(int left, int top, int right, int bottom) {
        if (mLastImeRect[0] == left && mLastImeRect[1] == top
                && mLastImeRect[2] == right && mLastImeRect[3] == bottom) {
            return;
        }
        mLastImeRect[0] = left;
        mLastImeRect[1] = top;
        mLastImeRect[2] = right;
        mLastImeRect[3] = bottom;
        try {
            NativeBridge.nativeSetImeFocusRect(left, top, right, bottom);
        } catch (Throwable ignored) {
            // Standalone Java tests without NativeBridge.
        }
    }

    /**
     * Dispatches live IME preedit composition (SDL_EVENT_TEXT_EDITING) into the focused view's
     * InputConnection (EditText, Compose BasicTextField, FlutterView).
     */
    public void dispatchTextComposition(String text, int cursorStart, int selectionLen, long inputSeq) {
        if (inputSeq > mPendingInputSeq) {
            mPendingInputSeq = inputSeq;
        }
        if (!mActive || mDecorView == null) return;
        View target = mFocusedWindow != null ? mFocusedWindow.rootView : mDecorView;
        if (target == null) return;
        View focused = target.findFocus();
        if (!(focused instanceof EditText) && (focused == null || !focused.onCheckIsTextEditor())) {
            EditText firstEdit = findFirstVisibleEditText(target);
            if (firstEdit != null) {
                firstEdit.requestFocus();
                focused = firstEdit;
            }
        }
        View icHost = focused != null ? focused : target;
        InputConnection ic = obtainInputConnection(icHost);
        if (ic != null) {
            try {
                if (text == null || text.isEmpty()) {
                    if (mImeComposingActive) {
                        ic.setComposingText("", 1);
                    }
                    ic.finishComposingText();
                    mImeComposingActive = false;
                } else {
                    ic.setComposingText(text, 1);
                    mImeComposingActive = true;
                }
            } catch (Throwable ignored) {
                // Best-effort IME composition.
            }
        } else if (focused instanceof EditText) {
            EditText et = (EditText) focused;
            Editable ed = et.getText();
            if (ed != null) {
                int cs = BaseInputConnection.getComposingSpanStart(ed);
                int ce = BaseInputConnection.getComposingSpanEnd(ed);
                if (text == null || text.isEmpty()) {
                    if (cs >= 0 && ce > cs) {
                        ed.delete(cs, ce);
                    }
                    BaseInputConnection.removeComposingSpans(ed);
                    mImeComposingActive = false;
                } else {
                    if (cs >= 0 && ce >= cs) {
                        ed.replace(cs, ce, text);
                        BaseInputConnection.setComposingSpans(ed);
                    } else {
                        insertTextIntoEditText(et, text);
                    }
                    mImeComposingActive = true;
                }
            }
        }
        reportFocusedImeRect(focused);
        mDirty = true;
    }

    public void dispatchText(String text, long inputSeq) {
        if (inputSeq > mPendingInputSeq) {
            mPendingInputSeq = inputSeq;
        }
        if (!mActive || text == null || text.isEmpty()) {
            return;
        }
        View target = mFocusedWindow != null ? mFocusedWindow.rootView : mDecorView;
        View focused = target.findFocus();
        if (!(focused instanceof EditText) && (focused == null || !focused.onCheckIsTextEditor())) {
            EditText firstEdit = findFirstVisibleEditText(target);
            if (firstEdit != null) {
                firstEdit.requestFocus();
                focused = firstEdit;
            }
        }
        // If an IME preedit composing span is active (EditText, Compose BasicTextField,
        // or FlutterView), commit via InputConnection so preedit text is cleanly replaced.
        if (focused instanceof EditText) {
            EditText et = (EditText) focused;
            Editable ed = et.getText();
            if (ed != null && (mImeComposingActive || BaseInputConnection.getComposingSpanStart(ed) >= 0)) {
                mImeComposingActive = false;
                InputConnection ic = obtainInputConnection(et);
                if (ic != null) {
                    try {
                        ic.commitText(text, 1);
                        reportFocusedImeRect(focused);
                        mDirty = true;
                        return;
                    } catch (Throwable ignored) {
                        // Fall through to standard commit path.
                    }
                }
                int cs = BaseInputConnection.getComposingSpanStart(ed);
                int ce = BaseInputConnection.getComposingSpanEnd(ed);
                if (cs >= 0 && ce >= cs) {
                    BaseInputConnection.removeComposingSpans(ed);
                    ed.replace(cs, ce, text);
                    reportFocusedImeRect(focused);
                    mDirty = true;
                    return;
                }
            }
        } else {
            // Custom editors may consume ACTION_MULTIPLE without inserting any text.
            // Deliver SDL text commits through their InputConnection first.
            mImeComposingActive = false;
            View icHost = focused != null ? focused : target;
            InputConnection ic = obtainInputConnection(icHost);
            if (ic != null) {
                try {
                    if (ic.commitText(text, 1)) {
                        reportFocusedImeRect(focused);
                        mDirty = true;
                        return;
                    }
                } catch (Throwable ignored) {
                    // Fall back to ACTION_MULTIPLE for key-only views.
                }
            }
        }
        long now = SystemClock.uptimeMillis();
        @SuppressWarnings("deprecation")
        KeyEvent multi = new KeyEvent(now, text, KeyCharacterMap.VIRTUAL_KEYBOARD, 0);
        CharSequence before = (focused instanceof EditText) ? ((EditText) focused).getText().toString() : null;
        boolean handled = dispatchKeyToWindow(target, multi);
        if (focused instanceof EditText) {
            EditText et = (EditText) focused;
            CharSequence after = et.getText().toString();
            if (!handled || (before != null && before.equals(after))) {
                insertTextIntoEditText(et, text);
            }
        }
        reportFocusedImeRect(focused);
        mDirty = true;
    }

    public boolean dispatchClearText(long inputSeq) {
        if (inputSeq > mPendingInputSeq) {
            mPendingInputSeq = inputSeq;
        }
        if (!mActive || mDecorView == null) {
            return false;
        }
        View target = mFocusedWindow != null ? mFocusedWindow.rootView : mDecorView;
        if (target == null) return false;
        View focused = target.findFocus();
        if (focused == null || !focused.isEnabled()) {
            return false;
        }
        if (!(focused instanceof EditText) && !focused.onCheckIsTextEditor()) {
            return false;
        }
        mImeComposingActive = false;
        if (focused instanceof EditText) {
            EditText et = (EditText) focused;
            Editable ed = et.getText();
            if (ed != null) {
                BaseInputConnection.removeComposingSpans(ed);
                ed.clear();
            } else {
                et.setText("");
            }
            Editable after = et.getText();
            if (after != null && after.length() > 0) {
                return false;
            }
            reportFocusedImeRect(focused);
            mDirty = true;
            return true;
        }
        InputConnection ic = obtainInputConnection(focused);
        if (ic == null) {
            return false;
        }
        ic.finishComposingText();
        boolean cleared = false;
        if (ic.performContextMenuAction(android.R.id.selectAll)) {
            cleared = ic.commitText("", 1);
        }
        if (!cleared) {
            final int kChunk = 16384;
            final int kMaxPasses = 64;
            for (int pass = 0; pass < kMaxPasses; pass++) {
                CharSequence sel = ic.getSelectedText(0);
                CharSequence before = ic.getTextBeforeCursor(kChunk, 0);
                CharSequence after = ic.getTextAfterCursor(kChunk, 0);
                if (sel == null && before == null && after == null) {
                    return false;
                }
                int selLen = sel != null ? sel.length() : 0;
                int beforeLen = before != null ? before.length() : 0;
                int afterLen = after != null ? after.length() : 0;
                if (selLen == 0 && beforeLen == 0 && afterLen == 0) {
                    cleared = true;
                    break;
                }
                if (selLen > 0) {
                    if (!ic.commitText("", 1)) {
                        return false;
                    }
                    continue;
                }
                if (!ic.deleteSurroundingText(beforeLen, afterLen)) {
                    return false;
                }
                // Guard against an InputConnection returning true without mutating its buffer.
                if (beforeLen < kChunk && afterLen < kChunk) {
                    CharSequence selAfter = ic.getSelectedText(0);
                    CharSequence beforeAfter = ic.getTextBeforeCursor(kChunk, 0);
                    CharSequence afterAfter = ic.getTextAfterCursor(kChunk, 0);
                    int remSel = selAfter != null ? selAfter.length() : 0;
                    int remBefore = beforeAfter != null ? beforeAfter.length() : 0;
                    int remAfter = afterAfter != null ? afterAfter.length() : 0;
                    if (remSel == 0 && remBefore == 0 && remAfter == 0) {
                        cleared = true;
                        break;
                    }
                    if (remBefore >= beforeLen && remAfter >= afterLen) {
                        return false;
                    }
                }
            }
        }
        if (!cleared) {
            return false;
        }
        reportFocusedImeRect(focused);
        mDirty = true;
        return true;
    }

    public boolean dispatchImeAction(int actionId, long inputSeq) {
        if (inputSeq > mPendingInputSeq) {
            mPendingInputSeq = inputSeq;
        }
        if (!mActive || mDecorView == null) {
            return false;
        }
        View target = mFocusedWindow != null ? mFocusedWindow.rootView : mDecorView;
        if (target == null) return false;
        View focused = target.findFocus();
        if (focused == null || !focused.isEnabled()) {
            return false;
        }
        if (!(focused instanceof EditText) && !focused.onCheckIsTextEditor()) {
            return false;
        }
        InputConnection ic = obtainInputConnection(focused);

        int resolvedAction = actionId;
        if (resolvedAction == EditorInfo.IME_ACTION_UNSPECIFIED) {
            if (mImeEditorInfo != null) {
                int opt = mImeEditorInfo.imeOptions & EditorInfo.IME_MASK_ACTION;
                if (opt != EditorInfo.IME_ACTION_UNSPECIFIED && opt != EditorInfo.IME_ACTION_NONE) {
                    resolvedAction = opt;
                }
            }
            if (resolvedAction == EditorInfo.IME_ACTION_UNSPECIFIED && focused instanceof TextView) {
                int opt = ((TextView) focused).getImeOptions() & EditorInfo.IME_MASK_ACTION;
                if (opt != EditorInfo.IME_ACTION_UNSPECIFIED && opt != EditorInfo.IME_ACTION_NONE) {
                    resolvedAction = opt;
                }
            }
            if (resolvedAction == EditorInfo.IME_ACTION_UNSPECIFIED) {
                resolvedAction = EditorInfo.IME_ACTION_DONE;
            }
        }

        boolean handled = false;
        if (ic != null) {
            ic.finishComposingText();
            handled = ic.performEditorAction(resolvedAction);
        } else if (focused instanceof TextView) {
            ((TextView) focused).onEditorAction(resolvedAction);
            handled = true;
        }
        if (!handled && (resolvedAction == EditorInfo.IME_ACTION_DONE
                || resolvedAction == EditorInfo.IME_ACTION_GO
                || resolvedAction == EditorInfo.IME_ACTION_SEARCH
                || resolvedAction == EditorInfo.IME_ACTION_SEND)) {
            dispatchKey(KeyEvent.KEYCODE_ENTER, inputSeq);
            return true;
        }
        if (!handled) {
            return false;
        }
        reportFocusedImeRect(focused);
        mDirty = true;
        return true;
    }

    private Object createAttachInfoForRoot(View rootView, WindowFrame frame) throws Exception {
        Class<?> attachInfoCls = Class.forName("android.view.View$AttachInfo");
        Class<?> iWindowSessionCls = Class.forName("android.view.IWindowSession");
        Class<?> iWindowCls = Class.forName("android.view.IWindow");
        Class<?> viewRootCls = Class.forName("android.view.ViewRootImpl");
        Class<?> callbacksCls = Class.forName("android.view.View$AttachInfo$Callbacks");

        Object session = HostServiceRegistry.createLocalAidlInterface("android.view.IWindowSession", null);
        Object window = HostServiceRegistry.createLocalAidlInterface("android.view.IWindow", null);
        Object callbacks = Proxy.newProxyInstance(
                callbacksCls.getClassLoader(),
                new Class<?>[]{callbacksCls},
                (proxy, method, args) -> HostServiceRegistry.defaultValueFor(method.getReturnType()));

        Object viewRootShell = allocateViewRootImplShell(viewRootCls, session, rootView, frame);

        Constructor<?> ctor = attachInfoCls.getDeclaredConstructor(
                iWindowSessionCls, iWindowCls, android.view.Display.class,
                viewRootCls, Handler.class, callbacksCls, android.content.Context.class);
        ctor.setAccessible(true);
        Object attachInfo = ctor.newInstance(
                session, window, mContext.getDisplay(), viewRootShell, mMainHandler, callbacks, mContext);

        setFieldIfPresent(viewRootCls, viewRootShell, "mAttachInfo", attachInfo);
        setFieldIfPresent(attachInfoCls, attachInfo, "mHasWindowFocus", false);
        setFieldIfPresent(attachInfoCls, attachInfo, "mWindowVisibility", mVisible ? View.VISIBLE : View.GONE);
        setFieldIfPresent(attachInfoCls, attachInfo, "mWindowLeft", 0);
        setFieldIfPresent(attachInfoCls, attachInfo, "mWindowTop", 0);
        setFieldIfPresent(attachInfoCls, attachInfo, "mInTouchMode", true);
        mRenderer.configureAttachInfo(attachInfo, rootView);
        return attachInfo;
    }

    private void attachRootView(View rootView, Object attachInfo, boolean isDecorView) throws Exception {
        HostWindowManager.clearPendingParent(rootView);
        Class<?> attachInfoCls = Class.forName("android.view.View$AttachInfo");
        Method assignParent = View.class.getDeclaredMethod("assignParent", ViewParent.class);
        assignParent.setAccessible(true);
        assignParent.invoke(rootView, this);

        Method dispatchAttach = View.class.getDeclaredMethod(
                "dispatchAttachedToWindow", attachInfoCls, int.class);
        dispatchAttach.setAccessible(true);

        if (isDecorView) {
            // Set AttachInfo directly on DecorView to avoid DecorView.onAttachedToWindow()
            // touching SurfaceControl callbacks, while preserving essential View attachment work
            // (floating ViewTreeObserver merge, pending FrameMetricsObservers, run queue) and
            // propagating full dispatchAttachedToWindow() to all children.
            Field attachField = View.class.getDeclaredField("mAttachInfo");
            attachField.setAccessible(true);
            attachField.set(rootView, attachInfo);
            try {
                Field attachCount = View.class.getDeclaredField("mWindowAttachCount");
                attachCount.setAccessible(true);
                attachCount.setInt(rootView, attachCount.getInt(rootView) + 1);
            } catch (Throwable ignored) {
                // Optional across API levels.
            }
            try {
                Field floatingField = View.class.getDeclaredField("mFloatingTreeObserver");
                floatingField.setAccessible(true);
                Object floating = floatingField.get(rootView);
                if (floating instanceof ViewTreeObserver) {
                    ViewTreeObserver infoVto = extractTreeObserver(attachInfo);
                    if (infoVto != null) {
                        Method merge = ViewTreeObserver.class.getDeclaredMethod("merge", ViewTreeObserver.class);
                        merge.setAccessible(true);
                        merge.invoke(infoVto, floating);
                    }
                    floatingField.set(rootView, null);
                }
            } catch (Throwable ignored) {
                // Best-effort ViewTreeObserver merge.
            }
            try {
                Method regFmo = View.class.getDeclaredMethod("registerPendingFrameMetricsObservers");
                regFmo.setAccessible(true);
                regFmo.invoke(rootView);
            } catch (Throwable ignored) {
                // Best-effort pending FrameMetricsObserver registration.
            }
            try {
                Field runQueueField = View.class.getDeclaredField("mRunQueue");
                runQueueField.setAccessible(true);
                Object runQueue = runQueueField.get(rootView);
                if (runQueue != null) {
                    Method exec = runQueue.getClass().getDeclaredMethod("executeActions", Handler.class);
                    exec.setAccessible(true);
                    exec.invoke(runQueue, mMainHandler);
                    runQueueField.set(rootView, null);
                }
            } catch (Throwable ignored) {
                // Best-effort pending View.post() queue flush.
            }
            if (rootView instanceof ViewGroup) {
                ViewGroup vg = (ViewGroup) rootView;
                for (int i = 0; i < vg.getChildCount(); i++) {
                    View child = vg.getChildAt(i);
                    if (child != null) {
                        dispatchAttach.invoke(child, attachInfo, View.VISIBLE);
                    }
                }
            }
        } else {
            dispatchAttach.invoke(rootView, attachInfo, View.VISIBLE);
        }
    }

    // allocateInstance bypasses ViewRootImpl's field initializers. RenderNode
    // position callbacks post these updates to the UI thread after a GPU frame.
    private static void installRectTracker(Class<?> rootClass, Object root, String field,
                                           String collectorName) throws ReflectiveOperationException {
        Class<?> tracker = Class.forName("android.view.ViewRootRectTracker");
        Constructor<?> ctor = tracker.getDeclaredConstructor(java.util.function.Function.class);
        ctor.setAccessible(true);
        Method collect = View.class.getDeclaredMethod(collectorName);
        collect.setAccessible(true);
        java.util.function.Function<View, ?> collector = view -> {
            try {
                return collect.invoke(view);
            } catch (ReflectiveOperationException e) {
                throw new IllegalStateException(collectorName, e);
            }
        };
        setRequiredField(rootClass, root, field, ctor.newInstance(collector));
    }

    private Object allocateViewRootImplShell(Class<?> viewRootCls, Object session, View rootView, WindowFrame frame)
            throws Exception {
        Class<?> unsafeClass = Class.forName("sun.misc.Unsafe");
        Field theUnsafe = unsafeClass.getDeclaredField("theUnsafe");
        theUnsafe.setAccessible(true);
        Object unsafe = theUnsafe.get(null);
        Method alloc = unsafeClass.getMethod("allocateInstance", Class.class);
        Object vri = alloc.invoke(unsafe, viewRootCls);

        setFieldIfPresent(viewRootCls, vri, "mContext", mContext);
        setFieldIfPresent(viewRootCls, vri, "mDisplay", mContext.getDisplay());
        setFieldIfPresent(viewRootCls, vri, "mBasePackageName", mContext.getPackageName());
        setFieldIfPresent(viewRootCls, vri, "mWindowSession", session);
        setFieldIfPresent(viewRootCls, vri, "mTransformHintListeners", new ArrayList<>());
        WindowManager.LayoutParams winAttrs = frame != null ? frame.params : null;
        setFieldIfPresent(viewRootCls, vri, "mWindowAttributes",
                winAttrs != null ? winAttrs : new WindowManager.LayoutParams());
        setFieldIfPresent(viewRootCls, vri, "mView", rootView);
        setFieldIfPresent(viewRootCls, vri, "mThread", Thread.currentThread());
        setFieldIfPresent(viewRootCls, vri, "mLooper", android.os.Looper.myLooper());
        setFieldIfPresent(viewRootCls, vri, "mChoreographer", Choreographer.getInstance());
        // Mark shell ViewRootImpl's traversal state as already scheduled so framework helpers
        // (e.g. EdgeToEdge InsetsController.setSystemBarsAppearance -> scheduleTraversals())
        // return cleanly as a no-op without posting an orphaned MessageQueue sync barrier.
        setFieldIfPresent(viewRootCls, vri, "mTraversalState",
                new java.util.concurrent.atomic.AtomicLong(-1L));
        setFieldIfPresent(viewRootCls, vri, "mTraversalScheduled", Boolean.TRUE);
        if (mRenderer.isHardwareAccelerated()) {
            setRequiredField(viewRootCls, vri, "mSurface", mRenderer.getSurface());
            setRequiredField(viewRootCls, vri, "mThreadedRendererViews", new ArrayList<>());
            setFieldIfPresent(viewRootCls, vri, "mThreadedRendererViewsCache", new ArrayList<>());
            setRequiredField(viewRootCls, vri, "mWindowCallbacks", new ArrayList<>());
        } else {
            setFieldIfPresent(viewRootCls, vri, "mSurface", mRenderer.getSurface());
            setFieldIfPresent(viewRootCls, vri, "mThreadedRendererViews", new ArrayList<>());
            setFieldIfPresent(viewRootCls, vri, "mThreadedRendererViewsCache", new ArrayList<>());
            setFieldIfPresent(viewRootCls, vri, "mWindowCallbacks", new ArrayList<>());
        }
        try {
            Class<?> vfiCls = Class.forName("android.view.ViewFrameInfo");
            Constructor<?> vfiCtor = vfiCls.getDeclaredConstructor();
            vfiCtor.setAccessible(true);
            setFieldIfPresent(viewRootCls, vri, "mViewFrameInfo", vfiCtor.newInstance());
        } catch (Throwable ignored) {
            // Optional across Android API levels.
        }
        try {
            Class<?> ieaCls = Class.forName("android.view.InputEventAssigner");
            Constructor<?> ieaCtor = ieaCls.getDeclaredConstructor();
            ieaCtor.setAccessible(true);
            setFieldIfPresent(viewRootCls, vri, "mInputEventAssigner", ieaCtor.newInstance());
        } catch (Throwable ignored) {
            // Optional across Android API levels.
        }
        installRectTracker(viewRootCls, vri, "mGestureExclusionTracker", "getSystemGestureExclusionRects");
        installRectTracker(viewRootCls, vri, "mKeepClearRectsTracker", "collectPreferKeepClearRects");
        installRectTracker(viewRootCls, vri, "mUnrestrictedKeepClearRectsTracker",
                "collectUnrestrictedPreferKeepClearRects");
        setFieldIfPresent(viewRootCls, vri, "mTag", "ArtletViewRoot");
        setFieldIfPresent(viewRootCls, vri, "mTempRect", new Rect());
        setFieldIfPresent(viewRootCls, vri, "mChildBoundingInsets", new Rect());
        // ViewRootImpl.getWindowVisibleDisplayFrame reads mTmpFrames even before relayout.
        Rect bounds = new Rect(0, 0, mRenderer.getWidth(), mRenderer.getHeight());
        setFieldIfPresent(viewRootCls, vri, "mWinFrame", bounds);
        Class<?> framesClass = Class.forName("android.window.ClientWindowFrames");
        Object frames = framesClass.getConstructor().newInstance();
        Rect[] displayFrames = {bounds,
                (Rect) framesClass.getField("displayFrame").get(frames),
                (Rect) framesClass.getField("frame").get(frames),
                (Rect) framesClass.getField("parentFrame").get(frames)};
        for (Rect rect : displayFrames) rect.set(bounds);
        setFieldIfPresent(viewRootCls, vri, "mTmpFrames", frames);
        // Mirror the lifetime of each attached root, including temporary dialogs.
        mDisplayFrames.put(vri, displayFrames);
        setFieldIfPresent(viewRootCls, vri, "mWidth", mRenderer.getWidth());
        setFieldIfPresent(viewRootCls, vri, "mHeight", mRenderer.getHeight());
        setFieldIfPresent(viewRootCls, vri, "mSurfaceSize",
                new Point(mRenderer.getWidth(), mRenderer.getHeight()));
        setFieldIfPresent(viewRootCls, vri, "mSurfaceSequenceId", 1);
        setFieldIfPresent(viewRootCls, vri, "mSurfaceChangedCallbacks", new ArrayList<>());
        setFieldIfPresent(viewRootCls, vri, "mSyncTarget", null);
        try {
            android.view.SurfaceControl.Transaction pendingTx =
                    new android.view.SurfaceControl.Transaction();
            android.view.SurfaceControl.Transaction scratchTx =
                    new android.view.SurfaceControl.Transaction();
            android.view.SurfaceControl.Transaction frameRateTx =
                    new android.view.SurfaceControl.Transaction();
            setFieldIfPresent(viewRootCls, vri, "mPendingTransaction", pendingTx);
            setFieldIfPresent(viewRootCls, vri, "mTransaction", scratchTx);
            setFieldIfPresent(viewRootCls, vri, "mFrameRateTransaction", frameRateTx);
            if (frame != null) {
                frame.control = new SurfaceControl.Builder()
                        .setName("ArtletRoot:" + (mActivity != null ? mActivity.getClass().getSimpleName() : "Window"))
                        .build();
                frame.pending = pendingTx;
                setFieldIfPresent(viewRootCls, vri, "mSurfaceControl", frame.control);
                Field f = SurfaceControl.class.getDeclaredField("mNativeObject");
                f.setAccessible(true);
                frame.controlId = f.getLong(frame.control);
                if (frame.controlId > 0L) sRootsBySurfaceControlId.put(frame.controlId, this);
                frame.inputReceiver = HostInputReceiver.attach(frame.controlId, vri, unsafe, alloc);
            }
        } catch (Throwable ignored) {
            // Best-effort SurfaceControl / Transaction shell initialization.
        }
        setFieldIfPresent(viewRootCls, vri, "mViewBoundsSandboxingEnabled", false);
        setFieldIfPresent(viewRootCls, vri, "mTmpLocation", new int[2]);
        setFieldIfPresent(viewRootCls, vri, "mTmpValue", new android.util.TypedValue());
        android.view.ViewConfiguration vc = android.view.ViewConfiguration.get(mContext);
        setFieldIfPresent(viewRootCls, vri, "mViewConfiguration", vc);
        int dpi = mContext.getResources().getDisplayMetrics().densityDpi;
        setFieldIfPresent(viewRootCls, vri, "mDensity", dpi);
        setFieldIfPresent(viewRootCls, vri, "mNoncompatDensity", dpi);

        try {
            Class<?> suiCls = Class.forName("android.view.ViewRootImpl$SystemUiVisibilityInfo");
            Constructor<?> suiCtor = suiCls.getDeclaredConstructor();
            suiCtor.setAccessible(true);
            setFieldIfPresent(viewRootCls, vri, "mCompatibleVisibilityInfo", suiCtor.newInstance());
        } catch (Throwable ignored) {
            // Optional across Android API levels.
        }

        try {
            Class<?> vrhCls = Class.forName("android.view.ViewRootImpl$ViewRootHandler");
            Constructor<?> vrhCtor = vrhCls.getDeclaredConstructor(viewRootCls);
            vrhCtor.setAccessible(true);
            setFieldIfPresent(viewRootCls, vri, "mHandler", vrhCtor.newInstance(vri));
        } catch (Throwable ignored) {
            // Optional across Android API levels.
        }

        try {
            Class<?> ioaCls = Class.forName("android.view.ViewRootImpl$InvalidateOnAnimationRunnable");
            Constructor<?> ioaCtor = ioaCls.getDeclaredConstructor(viewRootCls);
            ioaCtor.setAccessible(true);
            setFieldIfPresent(viewRootCls, vri, "mInvalidateOnAnimationRunnable", ioaCtor.newInstance(vri));
        } catch (Throwable ignored) {
            // Optional across Android API levels.
        }

        try {
            Class<?> hostCls = Class.forName("android.view.ViewRootInsetsControllerHost");
            Constructor<?> hostCtor = hostCls.getDeclaredConstructor(viewRootCls);
            hostCtor.setAccessible(true);
            Object insetsHost = hostCtor.newInstance(vri);
            Class<?> icCls = Class.forName("android.view.InsetsController");
            Class<?> hostIface = Class.forName("android.view.InsetsController$Host");
            Constructor<?> icCtor = icCls.getDeclaredConstructor(hostIface);
            icCtor.setAccessible(true);
            Object ic = icCtor.newInstance(insetsHost);
            setFieldIfPresent(viewRootCls, vri, "mInsetsController", ic);
            if (rootView == mDecorView) {
                mDecorViewRootImpl = vri;
                mDecorInsetsController = ic;
                replayPendingInsetsController(rootView, ic);
            }
        } catch (Throwable ignored) {
            // Optional across Android API levels.
        }

        try {
            Class<?> hiCls = Class.forName("android.view.HandwritingInitiator");
            Class<?> immCls = Class.forName("android.view.inputmethod.InputMethodManager");
            Constructor<?> hiCtor = hiCls.getDeclaredConstructor(
                    android.view.ViewConfiguration.class, immCls);
            hiCtor.setAccessible(true);
            setFieldIfPresent(viewRootCls, vri, "mHandwritingInitiator", hiCtor.newInstance(vc, null));
        } catch (Throwable ignored) {
            // Optional across Android API levels.
        }

        try {
            Class<?> ifcCls = Class.forName("android.view.ImeFocusController");
            Class<?> delCls = Class.forName("android.view.ImeFocusController$InputMethodManagerDelegate");
            Constructor<?> ifcCtor = ifcCls.getDeclaredConstructor(viewRootCls);
            ifcCtor.setAccessible(true);
            Object ifc = ifcCtor.newInstance(vri);
            Object delProxy = Proxy.newProxyInstance(
                    delCls.getClassLoader(),
                    new Class<?>[]{delCls},
                    (proxy, method, args) -> HostServiceRegistry.defaultValueFor(method.getReturnType()));
            Method setDel = ifcCls.getMethod("setImmDelegate", delCls);
            setDel.invoke(ifc, delProxy);
            setFieldIfPresent(viewRootCls, vri, "mImeFocusController", ifc);
        } catch (Throwable ignored) {
            // Optional across Android API levels.
        }

        try {
            Class<?> backCls = Class.forName("android.window.WindowOnBackInvokedDispatcher");
            Constructor<?> backCtor = backCls.getDeclaredConstructor(
                    android.content.Context.class, android.os.Looper.class);
            backCtor.setAccessible(true);
            Object backDispatcher = backCtor.newInstance(mContext, android.os.Looper.myLooper());
            setFieldIfPresent(viewRootCls, vri, "mOnBackInvokedDispatcher", backDispatcher);
            if (rootView == mDecorView && mActivity != null) {
                // DecorView attachment is emulated, so explicitly transfer
                // PhoneWindow's pending callbacks to the real dispatcher.
                Object proxy = mActivity.getOnBackInvokedDispatcher();
                backCls.getMethod("updateContext", android.content.Context.class).invoke(backDispatcher, mActivity);
                proxy.getClass().getMethod("setActualDispatcher", android.window.OnBackInvokedDispatcher.class)
                        .invoke(proxy, backDispatcher);
                mMainWindow.backDispatcher = backDispatcher;
            } else if (rootView != null && rootView.getClass().getName().endsWith("DecorView")) {
                // Transfer Dialog/ModalBottomSheet PhoneWindow back callbacks onto the overlay dispatcher.
                try {
                    Field winField = rootView.getClass().getDeclaredField("mWindow");
                    winField.setAccessible(true);
                    Object win = winField.get(rootView);
                    if (win instanceof android.view.Window) {
                        Object proxy = ((android.view.Window) win).getOnBackInvokedDispatcher();
                        backCls.getMethod("updateContext", android.content.Context.class)
                                .invoke(backDispatcher, rootView.getContext());
                        proxy.getClass().getMethod("setActualDispatcher",
                                android.window.OnBackInvokedDispatcher.class)
                                .invoke(proxy, backDispatcher);
                    }
                } catch (Throwable ignored) {
                    // Best-effort overlay Window back dispatcher handoff.
                }
            }
        } catch (Throwable ignored) {
            // Optional across Android API levels.
        }

        try {
            Class<?> uhkCls = Class.forName("android.view.ViewRootImpl$UnhandledKeyManager");
            Constructor<?> uhkCtor = uhkCls.getDeclaredConstructor();
            uhkCtor.setAccessible(true);
            setFieldIfPresent(viewRootCls, vri, "mUnhandledKeyManager", uhkCtor.newInstance());
        } catch (Throwable ignored) {
            // Optional across Android API levels.
        }

        return vri;
    }

    private static void insertTextIntoEditText(EditText et, String text) {
        Editable ed = et.getText();
        if (ed == null) {
            et.setText(text);
            return;
        }
        int start = et.getSelectionStart();
        int end = et.getSelectionEnd();
        if (start < 0 || end < 0) {
            ed.append(text);
        } else {
            int lo = Math.min(start, end);
            int hi = Math.max(start, end);
            ed.replace(lo, hi, text);
        }
    }

    private static EditText findFirstVisibleEditText(View v) {
        if (v == null || v.getVisibility() != View.VISIBLE) return null;
        if (v instanceof EditText && v.isEnabled()) return (EditText) v;
        if (v instanceof ViewGroup) {
            ViewGroup vg = (ViewGroup) v;
            for (int i = 0; i < vg.getChildCount(); i++) {
                EditText found = findFirstVisibleEditText(vg.getChildAt(i));
                if (found != null) return found;
            }
        }
        return null;
    }

    private static char asciiForKeyCode(int keyCode) {
        if (keyCode >= KeyEvent.KEYCODE_A && keyCode <= KeyEvent.KEYCODE_Z) {
            return (char) ('a' + (keyCode - KeyEvent.KEYCODE_A));
        }
        if (keyCode >= KeyEvent.KEYCODE_0 && keyCode <= KeyEvent.KEYCODE_9) {
            return (char) ('0' + (keyCode - KeyEvent.KEYCODE_0));
        }
        if (keyCode == KeyEvent.KEYCODE_SPACE) return ' ';
        if (keyCode == KeyEvent.KEYCODE_ENTER) return '\n';
        if (keyCode == KeyEvent.KEYCODE_PERIOD) return '.';
        if (keyCode == KeyEvent.KEYCODE_COMMA) return ',';
        if (keyCode == KeyEvent.KEYCODE_MINUS) return '-';
        return 0;
    }

    private void cancelScheduledTraversal() {
        mTraversalScheduled = false;
        if (mRemoveCallbacksMethod != null) {
            try {
                Choreographer choreographer = Choreographer.getInstance();
                mRemoveCallbacksMethod.invoke(
                        choreographer, CHOREOGRAPHER_CALLBACK_TRAVERSAL, mTraversalRunnable, null);
            } catch (Throwable ignored) {
                // Best-effort Choreographer cancellation.
            }
        }
        if (mMainHandler != null) {
            mMainHandler.removeCallbacks(mTraversalRunnable);
        }
    }

    private static void notifyActiveRendererToNative(String rendererName, long surfaceId, long generation) {
        try {
            NativeBridge.nativeSetActiveWindowRenderer(rendererName, surfaceId, generation);
        } catch (Throwable ignored) {
            // Standalone Java tests may run without NativeBridge registered.
        }
    }

    private static void dispatchVisibilityAggregatedBestEffort(View view, boolean visible) {
        if (view == null) return;
        try {
            Method m = View.class.getDeclaredMethod("dispatchVisibilityAggregated", boolean.class);
            m.setAccessible(true);
            m.invoke(view, visible);
        } catch (Throwable ignored) {
            // Optional across Android API levels.
        }
    }

    private static void clearParentBestEffort(View view) {
        if (view == null) return;
        try {
            Method assignParent = View.class.getDeclaredMethod("assignParent", ViewParent.class);
            assignParent.setAccessible(true);
            assignParent.invoke(view, new Object[]{null});
        } catch (Throwable ignored) {
            // Best-effort ViewParent clear on detach.
        }
    }

    private static void detachViewBestEffort(View view) {
        if (view == null) return;
        try {
            Method detach = View.class.getDeclaredMethod("dispatchDetachedFromWindow");
            detach.setAccessible(true);
            detach.invoke(view);
        } catch (Throwable ignored) {
            // Best-effort cleanup on window detach.
        } finally {
            clearParentBestEffort(view);
        }
    }

    private static void detachDecorChildrenBestEffort(View decorView) {
        try {
            if (decorView instanceof ViewGroup) {
                ViewGroup vg = (ViewGroup) decorView;
                for (int i = 0; i < vg.getChildCount(); i++) {
                    View child = vg.getChildAt(i);
                    if (child == null) continue;
                    try {
                        Method detach = View.class.getDeclaredMethod("dispatchDetachedFromWindow");
                        detach.setAccessible(true);
                        detach.invoke(child);
                    } catch (Throwable ignored) {
                        // Best-effort child detach (leave ViewGroup child parent intact for reuse).
                    }
                }
            }
            try {
                Field attachField = View.class.getDeclaredField("mAttachInfo");
                attachField.setAccessible(true);
                attachField.set(decorView, null);
            } catch (Throwable ignored) {
                // Best-effort detach cleanup.
            }
        } finally {
            clearParentBestEffort(decorView);
        }
    }

    private static ViewTreeObserver extractTreeObserver(Object attachInfo) {
        if (attachInfo == null) return null;
        try {
            Field f = attachInfo.getClass().getDeclaredField("mTreeObserver");
            f.setAccessible(true);
            Object vto = f.get(attachInfo);
            return (vto instanceof ViewTreeObserver) ? (ViewTreeObserver) vto : null;
        } catch (Throwable ignored) {
            return null;
        }
    }

    private static void dispatchTreeObserverGlobalLayout(Object attachInfo) {
        ViewTreeObserver vto = extractTreeObserver(attachInfo);
        if (vto != null) {
            vto.dispatchOnGlobalLayout();
        }
    }

    private static boolean dispatchTreeObserverPreDraw(Object attachInfo) {
        ViewTreeObserver vto = extractTreeObserver(attachInfo);
        if (vto != null) {
            return vto.dispatchOnPreDraw();
        }
        return false;
    }

    private static void dispatchTreeObserverWindowFocusChange(Object attachInfo, boolean hasFocus) {
        ViewTreeObserver vto = extractTreeObserver(attachInfo);
        if (vto == null) return;
        Method m;
        try {
            m = ViewTreeObserver.class.getDeclaredMethod("dispatchOnWindowFocusChange", boolean.class);
            m.setAccessible(true);
        } catch (Throwable ignored) {
            // Optional across Android API levels.
            return;
        }
        try {
            m.invoke(vto, hasFocus);
        } catch (java.lang.reflect.InvocationTargetException e) {
            Throwable cause = e.getCause();
            if (cause instanceof RuntimeException) throw (RuntimeException) cause;
            if (cause instanceof Error) throw (Error) cause;
        } catch (IllegalAccessException ignored) {
            // Unreachable after setAccessible(true).
        }
    }

    private static void dispatchTreeObserverDraw(Object attachInfo) {
        ViewTreeObserver vto = extractTreeObserver(attachInfo);
        if (vto != null) {
            vto.dispatchOnDraw();
        }
    }

    @SuppressWarnings("unchecked")
    private void dispatchTreeObserverFrameCommitCallbacks(Object attachInfo) {
        ViewTreeObserver vto = extractTreeObserver(attachInfo);
        if (vto == null || mMainHandler == null) return;
        try {
            Method cap = ViewTreeObserver.class.getDeclaredMethod("captureFrameCommitCallbacks");
            cap.setAccessible(true);
            ArrayList<Runnable> callbacks = (ArrayList<Runnable>) cap.invoke(vto);
            if (callbacks != null && !callbacks.isEmpty()) {
                for (Runnable r : callbacks) {
                    if (r != null) {
                        mMainHandler.post(r);
                    }
                }
            }
        } catch (Throwable ignored) {
            // Optional across Android API levels.
        }
    }

    private static void setRequiredField(Class<?> cls, Object obj, String name, Object val) {
        try {
            Field f = cls.getDeclaredField(name);
            f.setAccessible(true);
            f.set(obj, val);
        } catch (Throwable t) {
            throw new IllegalStateException(
                    "Required field " + cls.getName() + "." + name + " missing or inaccessible", t);
        }
    }

    private static void setFieldIfPresent(Class<?> cls, Object obj, String name, Object val) {
        try {
            Field f = cls.getDeclaredField(name);
            f.setAccessible(true);
            f.set(obj, val);
        } catch (Throwable ignored) {
            // Optional across Android API levels.
        }
    }

    // ---- android.view.ViewParent implementation ----

    @Override
    public void requestLayout() {
        mLayoutRequested = true;
        mDirty = true;
        scheduleTraversals();
    }

    @Override
    public boolean isLayoutRequested() {
        return mLayoutRequested;
    }

    @Override
    public void requestTransparentRegion(View child) {}

    @Override
    public void onDescendantInvalidated(View child, View target) {
        mDirty = true;
        scheduleTraversals();
    }

    @Override
    @SuppressWarnings("deprecation")
    public void invalidateChild(View child, Rect r) {
        mDirty = true;
        scheduleTraversals();
    }

    @Override
    @SuppressWarnings("deprecation")
    public ViewParent invalidateChildInParent(int[] location, Rect r) {
        mDirty = true;
        scheduleTraversals();
        return null;
    }

    @Override
    public ViewParent getParent() {
        return null;
    }

    @Override
    public void requestChildFocus(View child, View focused) {
        if (focused != mImeFocusedView) {
            releaseImeConnection();
        }
        reportFocusedImeRect(focused);
        mDirty = true;
        scheduleTraversals();
    }

    @Override
    public void recomputeViewAttributes(View child) {}

    @Override
    public void clearChildFocus(View child) {
        if (mActive && child.hasWindowFocus()) clearImeConnectionAndRect();
        mDirty = true;
        scheduleTraversals();
    }

    @Override
    public boolean getChildVisibleRect(View child, Rect r, Point offset) {
        if (r != null) {
            return r.intersect(0, 0, mRenderer.getWidth(), mRenderer.getHeight());
        }
        return true;
    }

    @Override
    public View focusSearch(View v, int direction) {
        return null;
    }

    @Override
    public View keyboardNavigationClusterSearch(View currentCluster, int direction) {
        return null;
    }

    @Override
    public void bringChildToFront(View child) {}

    @Override
    public void focusableViewAvailable(View v) {}

    @Override
    public boolean showContextMenuForChild(View originalView) {
        return false;
    }

    @Override
    public boolean showContextMenuForChild(View originalView, float x, float y) {
        return false;
    }

    @Override
    public void createContextMenu(ContextMenu menu) {}

    @Override
    public ActionMode startActionModeForChild(View originalView, ActionMode.Callback callback) {
        return null;
    }

    @Override
    public ActionMode startActionModeForChild(View originalView, ActionMode.Callback callback, int type) {
        return null;
    }

    @Override
    public void childDrawableStateChanged(View child) {
        mDirty = true;
        scheduleTraversals();
    }

    @Override
    public void requestDisallowInterceptTouchEvent(boolean disallowIntercept) {}

    @Override
    public boolean requestChildRectangleOnScreen(View child, Rect rectangle, boolean immediate) {
        return false;
    }

    @Override
    public boolean requestSendAccessibilityEvent(View child, AccessibilityEvent event) {
        return false;
    }

    @Override
    public void childHasTransientStateChanged(View child, boolean hasTransientState) {}

    @Override
    public void requestFitSystemWindows() {
        if (!mInApplyInsets) {
            mApplyInsetsRequested = true;
        }
        requestLayout();
    }

    private HostWindowInsets.ComputedInsets computeCurrentWindowInsets(int width, int height) {
        int dpi = mContext != null && mContext.getDeviceState() != null
                ? mContext.getDeviceState().densityDpi
                : DeviceState.DEFAULT_DENSITY_DPI;
        return HostWindowInsets.computeForWindow(
                width, height, dpi, mActivity, mDecorView, mDecorInsetsController);
    }

    private void seedWindowInsetsBestEffort(int width, int height, boolean dispatch) {
        HostWindowInsets.ComputedInsets computed = computeCurrentWindowInsets(width, height);
        applyWindowInsetsLocked(computed, width, height, dispatch);
    }

    private void applyWindowInsetsLocked(HostWindowInsets.ComputedInsets computed,
                                         int width,
                                         int height,
                                         boolean dispatch) {
        mLastComputedInsets = computed;
        HostWindowInsets.applyToViewRootShell(mDecorViewRootImpl, mMainWindow.attachInfo, computed, width, height);
        if (dispatch && mDecorView != null) {
            boolean prevInApply = mInApplyInsets;
            mInApplyInsets = true;
            try {
                mDecorView.dispatchApplyWindowInsets(computed.windowInsets);
            } catch (Throwable t) {
                System.err.println("[Artlet][Insets] dispatchApplyWindowInsets warning: " + t);
            } finally {
                mInApplyInsets = prevInApply;
            }
        }
    }

    private static void replayPendingInsetsController(View decorView, Object insetsController) {
        if (decorView == null || insetsController == null) return;
        try {
            Field f = decorView.getClass().getDeclaredField("mPendingInsetsController");
            f.setAccessible(true);
            Object pending = f.get(decorView);
            if (pending != null) {
                Method replay = pending.getClass().getMethod("replayAndAttach", insetsController.getClass());
                replay.setAccessible(true);
                replay.invoke(pending, insetsController);
            }
        } catch (Throwable ignored) {
            // Optional across Android framework versions.
        }
    }

    private void appendVirtualSystemBarLayers(HostWindowScene scene,
                                              int width,
                                              int height,
                                              HostWindowInsets.ComputedInsets computed) {
        if (computed == null || mContext == null) return;
        dev.artlet.services.VirtualDeviceConfig.DisplayConfig cfg =
                dev.artlet.services.VirtualDeviceConfig.get().display;

        if (cfg.virtualStatusBar && computed.statusBarVisible && computed.statusBarPx > 0) {
            try {
                boolean created = false;
                if (mVirtualStatusBarView == null) {
                    mVirtualStatusBarView = new HostSystemBarsOverlay.StatusBarView(mContext);
                    mVirtualStatusBarAttachInfo = createAttachInfoForRoot(mVirtualStatusBarView, null);
                    attachRootView(mVirtualStatusBarView, mVirtualStatusBarAttachInfo, /*isDecorView=*/false);
                    created = true;
                }
                boolean lightIcons = HostWindowInsets.isLightStatusBar(
                        mActivity, mDecorView, mDecorInsetsController);
                int winStatusColor = HostWindowInsets.getStatusBarColor(mActivity);
                boolean decorFits = HostWindowInsets.isDecorFitsSystemWindows(mActivity);
                int bgColor;
                if (android.graphics.Color.alpha(winStatusColor) > 0) {
                    bgColor = winStatusColor;
                } else if (decorFits) {
                    bgColor = lightIcons ? 0xF2F3F5F8 : 0xE0181A1F;
                } else {
                    bgColor = android.graphics.Color.TRANSPARENT;
                }
                mVirtualStatusBarView.updateStyle(lightIcons, bgColor, computed.cutoutTopPx);
                int barH = Math.min(computed.statusBarPx, height);
                boolean resized = mVirtualStatusBarView.getWidth() != width
                        || mVirtualStatusBarView.getHeight() != barH;
                int wSpec = View.MeasureSpec.makeMeasureSpec(width, View.MeasureSpec.EXACTLY);
                int hSpec = View.MeasureSpec.makeMeasureSpec(barH, View.MeasureSpec.EXACTLY);
                mVirtualStatusBarView.measure(wSpec, hSpec);
                mVirtualStatusBarView.layout(0, 0, width, barH);
                if (created || resized) {
                    mVirtualStatusBarView.invalidate();
                }
                scene.addSystemBar(mVirtualStatusBarView, mVirtualStatusBarAttachInfo, 0, mRenderer);
            } catch (Throwable t) {
                System.err.println("[Artlet][StatusBar] Warning rendering virtual status bar: " + t);
            }
        }

        if (cfg.virtualNavBar && computed.navBarVisible && computed.navBarPx > 0) {
            try {
                boolean created = false;
                if (mVirtualNavBarView == null) {
                    mVirtualNavBarView = new HostSystemBarsOverlay.NavBarView(mContext);
                    mVirtualNavBarAttachInfo = createAttachInfoForRoot(mVirtualNavBarView, null);
                    attachRootView(mVirtualNavBarView, mVirtualNavBarAttachInfo, /*isDecorView=*/false);
                    created = true;
                }
                boolean lightIcons = HostWindowInsets.isLightNavBar(
                        mActivity, mDecorView, mDecorInsetsController);
                mVirtualNavBarView.updateStyle(lightIcons);
                int barH = Math.min(computed.navBarPx, height);
                boolean resized = mVirtualNavBarView.getWidth() != width
                        || mVirtualNavBarView.getHeight() != barH;
                int wSpec = View.MeasureSpec.makeMeasureSpec(width, View.MeasureSpec.EXACTLY);
                int hSpec = View.MeasureSpec.makeMeasureSpec(barH, View.MeasureSpec.EXACTLY);
                mVirtualNavBarView.measure(wSpec, hSpec);
                mVirtualNavBarView.layout(0, 0, width, barH);
                if (created || resized) {
                    mVirtualNavBarView.invalidate();
                }
                scene.addSystemBar(mVirtualNavBarView, mVirtualNavBarAttachInfo, height - barH, mRenderer);
            } catch (Throwable t) {
                System.err.println("[Artlet][NavBar] Warning rendering virtual nav bar: " + t);
            }
        }
    }

    private void detachVirtualSystemBars() {
        if (mVirtualStatusBarView != null) {
            try {
                mRenderer.destroyWindowHardwareResources(mVirtualStatusBarView);
                detachViewBestEffort(mVirtualStatusBarView);
                clearParentBestEffort(mVirtualStatusBarView);
            } catch (Throwable ignored) {
                // Best-effort virtual bar cleanup.
            }
            mVirtualStatusBarView = null;
            mVirtualStatusBarAttachInfo = null;
        }
        if (mVirtualNavBarView != null) {
            try {
                mRenderer.destroyWindowHardwareResources(mVirtualNavBarView);
                detachViewBestEffort(mVirtualNavBarView);
                clearParentBestEffort(mVirtualNavBarView);
            } catch (Throwable ignored) {
                // Best-effort virtual bar cleanup.
            }
            mVirtualNavBarView = null;
            mVirtualNavBarAttachInfo = null;
        }
    }

    @Override
    public ViewParent getParentForAccessibility() {
        return null;
    }

    @Override
    public void notifySubtreeAccessibilityStateChanged(View child, View source, int changeType) {}

    @Override
    public boolean canResolveLayoutDirection() {
        return true;
    }

    @Override
    public boolean isLayoutDirectionResolved() {
        return true;
    }

    @Override
    public int getLayoutDirection() {
        return View.LAYOUT_DIRECTION_LTR;
    }

    @Override
    public boolean canResolveTextDirection() {
        return true;
    }

    @Override
    public boolean isTextDirectionResolved() {
        return true;
    }

    @Override
    public int getTextDirection() {
        return View.TEXT_DIRECTION_LTR;
    }

    @Override
    public boolean canResolveTextAlignment() {
        return true;
    }

    @Override
    public boolean isTextAlignmentResolved() {
        return true;
    }

    @Override
    public int getTextAlignment() {
        return View.TEXT_ALIGNMENT_GRAVITY;
    }

    @Override
    public boolean onStartNestedScroll(View child, View target, int nestedScrollAxes) {
        return false;
    }

    @Override
    public void onNestedScrollAccepted(View child, View target, int nestedScrollAxes) {}

    @Override
    public void onStopNestedScroll(View target) {}

    @Override
    public void onNestedScroll(View target, int dxConsumed, int dyConsumed, int dxUnconsumed, int dyUnconsumed) {}

    @Override
    public void onNestedPreScroll(View target, int dx, int dy, int[] consumed) {}

    @Override
    public boolean onNestedFling(View target, float velocityX, float velocityY, boolean consumed) {
        return false;
    }

    @Override
    public boolean onNestedPreFling(View target, float velocityX, float velocityY) {
        return false;
    }

    @Override
    public boolean onNestedPrePerformAccessibilityAction(View target, int action, Bundle arguments) {
        return false;
    }
}
