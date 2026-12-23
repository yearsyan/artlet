package dev.artlet.window;

import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.view.Surface;
import android.view.View;

import java.lang.reflect.Field;
import java.util.HashMap;
import java.util.Map;
import java.util.WeakHashMap;
import java.util.function.Supplier;

/**
 * Software CPU renderer backed by HostSurface / HostFrameSurface (ARGB_8888 Bitmap).
 * Preserves Artlet's deterministic CPU golden output bit-for-bit.
 */
public final class HostSoftwareRenderer implements HostRenderer {
    private final HostSurface mSurface;
    private final Map<Long, HostChildLayer.CachedBitmap> mChildBitmaps = new HashMap<>();
    private final Map<View, Bitmap> mMixedContent = new WeakHashMap<>();
    private volatile boolean mActive = true;
    private Supplier<String> mPendingTreeSupplier;
    private long mPendingInputSeq;
    private boolean mFrameCommitted;

    public HostSoftwareRenderer(int width, int height) {
        mSurface = new HostSurface(width, height, backing -> {
            if (!mActive) return;
            Supplier<String> supplier = mPendingTreeSupplier;
            String treeJson = supplier != null ? supplier.get() : "[]";
            mFrameCommitted = backing.commit(treeJson, mPendingInputSeq);
        });
    }

    @Override
    public String name() {
        return "cpu";
    }

    @Override
    public boolean isHardwareAccelerated() {
        return false;
    }

    @Override
    public Surface getSurface() {
        return mSurface;
    }

    @Override
    public long getSurfaceId() {
        return 0L;
    }

    @Override
    public int getWidth() {
        return mSurface.getWidth();
    }

    @Override
    public int getHeight() {
        return mSurface.getHeight();
    }

    @Override
    public boolean isValid() {
        return mSurface.isValid();
    }

    @Override
    public void configureAttachInfo(Object attachInfo, View rootView) {
        if (attachInfo == null) return;
        Class<?> cls = attachInfo.getClass();
        setFieldIfPresent(cls, attachInfo, "mRootView", rootView);
        setFieldIfPresent(cls, attachInfo, "mHardwareAccelerated", Boolean.FALSE);
        setFieldIfPresent(cls, attachInfo, "mHardwareAccelerationRequested", Boolean.FALSE);
        setFieldIfPresent(cls, attachInfo, "mThreadedRenderer", null);
    }

    @Override
    public void setupForRoot(Object attachInfo) {
        // Software renderer needs no additional setup after attachInfo wiring.
    }

    @Override
    public boolean resize(int width, int height, Object attachInfo) {
        return mSurface.resize(width, height);
    }

    @Override
    public void setActive(boolean active) {
        mActive = active;
    }

    @Override
    public boolean hasPendingRedraw() {
        return false;
    }

    @Override
    public void unregisterFrameMetricsObservers(View rootView) {
        // Software renderer does not register HardwareRendererObservers.
    }

    @Override
    public void destroySubtreeResources(View rootView) {
        mMixedContent.remove(rootView);
    }

    /** Only used in a mixed stack. Preserve software Canvas semantics for opted-out windows. */
    Bitmap drawForHardwareScene(View view, boolean reuse) {
        int width = Math.max(1, view.getWidth());
        int height = Math.max(1, view.getHeight());
        Bitmap bitmap = mMixedContent.get(view);
        if (bitmap == null || bitmap.getWidth() != width || bitmap.getHeight() != height) {
            bitmap = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888);
            mMixedContent.put(view, bitmap);
        } else if (reuse && !view.isDirty() && !view.isLayoutRequested()) {
            return bitmap;
        }
        bitmap.eraseColor(Color.TRANSPARENT);
        view.draw(new Canvas(bitmap));
        return bitmap;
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
        if (!mActive || !mSurface.isValid()) {
            return DrawResult.INACTIVE;
        }
        mPendingTreeSupplier = treeJsonSupplier;
        mPendingInputSeq = inputSeq;
        mFrameCommitted = false;

        Canvas canvas = mSurface.lockCanvas(null);
        boolean drawSucceeded = false;
        try {
            for (HostWindowScene.Layer layer : scene.layers) {
                if (layer.attachInfo != null) {
                    setFieldIfPresent(layer.attachInfo.getClass(), layer.attachInfo, "mDrawingTime", drawingTimeMs);
                }
            }
            scene.draw(canvas, mChildBitmaps);
            drawSucceeded = true;
        } finally {
            try {
                if (drawSucceeded) {
                    mSurface.unlockCanvasAndPost(canvas);
                } else {
                    mSurface.unlockCanvasAndDiscard(canvas);
                }
            } finally {
                mPendingTreeSupplier = null;
            }
        }
        return mFrameCommitted ? DrawResult.COMMITTED : DrawResult.FAILED;
    }

    @Override
    public void release(View decorView) {
        mActive = false;
        mMixedContent.clear();
        HostChildLayer.clearCache(mChildBitmaps);
        mSurface.release();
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
}
