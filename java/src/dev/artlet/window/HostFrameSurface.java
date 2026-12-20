package dev.artlet.window;

import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Rect;
import android.view.View;

import java.nio.ByteBuffer;

import dev.artlet.bootstrap.NativeBridge;

/**
 * Software CPU Skia surface backing store over an ARGB_8888 Bitmap.
 * Shared by HostSurface (android.view.Surface adapter) and direct software render paths.
 */
public final class HostFrameSurface {
    private int mWidth;
    private int mHeight;
    private Bitmap mBitmap;
    private Canvas mCanvas;
    private int[] mArgbBuffer;
    // N32 is either RGBA or BGRA depending on the host Skia build. Detect
    // the native layout once without assuming anything about the host CPU.
    private static final int LAYOUT = detectLayout();

    private static int detectLayout() {
        Bitmap probe = Bitmap.createBitmap(1, 1, Bitmap.Config.ARGB_8888);
        try {
            if (probe.getByteCount() != 4) return 0;
            ByteBuffer bytes = ByteBuffer.allocateDirect(4);
            probe.eraseColor(0xff112233);
            probe.copyPixelsToBuffer(bytes);
            int value = bytes.getInt(0);
            if (value == 0x112233ff) return 1;
            if (value == 0x332211ff) return 2;
            return 0;
        } finally {
            probe.recycle();
        }
    }
    private int mLockedSaveCount = -1;

    public HostFrameSurface(int width, int height) {
        mWidth = Math.max(1, width);
        mHeight = Math.max(1, height);
        mBitmap = Bitmap.createBitmap(mWidth, mHeight, Bitmap.Config.ARGB_8888);
        mCanvas = new Canvas(mBitmap);
    }

    public boolean resize(int width, int height) {
        int newW = Math.max(1, width);
        int newH = Math.max(1, height);
        if (mLockedSaveCount >= 0 || mBitmap.isRecycled()) {
            return false;
        }
        if (newW == mWidth && newH == mHeight) {
            return true;
        }
        Bitmap oldBitmap = mBitmap;
        Bitmap newBitmap = Bitmap.createBitmap(newW, newH, Bitmap.Config.ARGB_8888);
        mWidth = newW;
        mHeight = newH;
        mBitmap = newBitmap;
        mCanvas = new Canvas(newBitmap);
        mArgbBuffer = null;
        if (!oldBitmap.isRecycled()) {
            oldBitmap.recycle();
        }
        return true;
    }

    public int getWidth() {
        return mWidth;
    }

    public int getHeight() {
        return mHeight;
    }

    public boolean isValid() {
        return !mBitmap.isRecycled();
    }

    public Canvas lockCanvas(Rect inOutDirty) {
        if (mBitmap.isRecycled()) {
            throw new IllegalStateException("HostFrameSurface has been released");
        }
        if (mLockedSaveCount >= 0) {
            throw new IllegalStateException("HostFrameSurface Canvas is already locked");
        }
        if (inOutDirty != null) {
            if (inOutDirty.isEmpty()) {
                inOutDirty.set(0, 0, mWidth, mHeight);
            } else {
                inOutDirty.intersect(0, 0, mWidth, mHeight);
            }
        }
        mLockedSaveCount = mCanvas.save();
        if (inOutDirty != null && !inOutDirty.isEmpty()) {
            mCanvas.clipRect(inOutDirty);
        }
        mBitmap.eraseColor(Color.WHITE);
        return mCanvas;
    }

    void unlock(Canvas canvas) {
        if (canvas != mCanvas || mLockedSaveCount < 0) {
            throw new IllegalArgumentException("Canvas was not locked by this HostFrameSurface");
        }
        try {
            mCanvas.restoreToCount(mLockedSaveCount);
        } finally {
            mLockedSaveCount = -1;
        }
    }

    public int[] unlockCanvasAndReadArgb(Canvas canvas) {
        unlock(canvas);
        return readArgb();
    }

    private int[] readArgb() {
        if (mArgbBuffer == null) mArgbBuffer = new int[mWidth * mHeight];
        mBitmap.getPixels(mArgbBuffer, 0, mWidth, 0, 0, mWidth, mHeight);
        return mArgbBuffer;
    }

    boolean commit(String tree, long seq) {
        if (LAYOUT != 0 && mBitmap.getRowBytes() == mWidth * 4) {
            int result = NativeBridge.nativeCommitBitmap(mBitmap, mWidth, mHeight, LAYOUT, tree, seq);
            if (result >= 0) return result != 0;
        }
        // Keep Android's exact unpremultiplication for non-opaque content.
        return NativeBridge.nativeCommitFrame(readArgb(), mWidth, mHeight, tree, seq);
    }

    public void unlockCanvasAndDiscard(Canvas canvas) {
        if (canvas != mCanvas || mLockedSaveCount < 0) {
            return;
        }
        try {
            mCanvas.restoreToCount(mLockedSaveCount);
        } finally {
            mLockedSaveCount = -1;
        }
    }

    public int[] renderView(View rootView) {
        int wSpec = View.MeasureSpec.makeMeasureSpec(mWidth, View.MeasureSpec.EXACTLY);
        int hSpec = View.MeasureSpec.makeMeasureSpec(mHeight, View.MeasureSpec.EXACTLY);
        rootView.measure(wSpec, hSpec);
        rootView.layout(0, 0, mWidth, mHeight);

        Canvas c = lockCanvas(null);
        try {
            rootView.draw(c);
        } finally {
            unlockCanvasAndReadArgb(c);
        }
        return mArgbBuffer;
    }

    public void release() {
        if (!mBitmap.isRecycled()) {
            mBitmap.recycle();
        }
    }
}
