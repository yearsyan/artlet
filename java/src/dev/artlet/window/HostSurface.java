package dev.artlet.window;

import android.graphics.Canvas;
import android.graphics.Rect;
import android.view.Surface;

/**
 * Software android.view.Surface implementation backed by HostFrameSurface (CPU Skia Bitmap).
 * Implements Android's standard lockCanvas() / unlockCanvasAndPost() contract without requiring
 * SurfaceFlinger or IGraphicBufferProducer, forwarding posted frames directly to Artlet's
 * shared-memory FrameBuffer pipeline.
 */
public final class HostSurface extends Surface {
    public interface OnFramePostedListener {
        void onFramePosted(HostFrameSurface surface);
    }

    private final HostFrameSurface mBacking;
    private final OnFramePostedListener mListener;
    private volatile boolean mReleased = false;

    public HostSurface(int width, int height, OnFramePostedListener listener) {
        super();
        mBacking = new HostFrameSurface(width, height);
        mListener = listener;
    }

    public int getWidth() {
        return mBacking.getWidth();
    }

    public int getHeight() {
        return mBacking.getHeight();
    }

    public boolean resize(int width, int height) {
        if (mReleased) {
            return false;
        }
        return mBacking.resize(width, height);
    }

    @Override
    public boolean isValid() {
        return !mReleased && mBacking.isValid();
    }

    @Override
    public Canvas lockCanvas(Rect inOutDirty)
            throws Surface.OutOfResourcesException, IllegalArgumentException {
        if (mReleased) {
            throw new IllegalStateException("HostSurface has been released");
        }
        return mBacking.lockCanvas(inOutDirty);
    }

    @Override
    public void unlockCanvasAndPost(Canvas canvas) {
        if (mReleased) {
            throw new IllegalStateException("HostSurface has been released");
        }
        mBacking.unlock(canvas);
        if (mListener != null) {
            mListener.onFramePosted(mBacking);
        }
    }

    public void unlockCanvasAndDiscard(Canvas canvas) {
        if (mReleased) {
            return;
        }
        mBacking.unlockCanvasAndDiscard(canvas);
    }

    @Override
    public void release() {
        if (!mReleased) {
            mReleased = true;
            mBacking.release();
        }
        super.release();
    }
}
