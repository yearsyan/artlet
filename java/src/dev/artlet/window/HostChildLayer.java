package dev.artlet.window;

import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.Rect;
import android.graphics.RectF;

import dev.artlet.bootstrap.NativeBridge;

import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;

/**
 * Immutable snapshot of a child SurfaceView / BLASTBufferQueue composited layer
 * queried from libartlet_gfx HostSurfaceRegistry.
 */
public final class HostChildLayer {
    // A transaction latched during drawing belongs to a later window frame.
    static native long nativeBeginFrame();
    private static native boolean nativeDrawBuffer(Canvas canvas, long surfaceId,
                                                   float width, float height, float alpha);
    static native void nativeFrameCommitted(long serial);

    public final long surfaceId;
    public final long frameNumber;
    public final float x;
    public final float y;
    public final float width;
    public final float height;
    public final boolean hasCrop;
    public final int cropL;
    public final int cropT;
    public final int cropR;
    public final int cropB;
    public final float alpha;
    public final float cornerRadius;
    public final int zOrder;
    public final boolean opaque;
    public final boolean hasBgColor;
    public final int bgColorArgb;
    public final int frameWidth;
    public final int frameHeight;
    private final boolean bufferBacked;

    public HostChildLayer(long surfaceId,
                          long frameNumber,
                          float x,
                          float y,
                          float width,
                          float height,
                          boolean hasCrop,
                          int cropL,
                          int cropT,
                          int cropR,
                          int cropB,
                          float alpha,
                          float cornerRadius,
                          int zOrder,
                          boolean opaque,
                          boolean hasBgColor,
                          int bgColorArgb,
                          int frameWidth,
                          int frameHeight,
                          boolean bufferBacked) {
        this.surfaceId = surfaceId;
        this.frameNumber = frameNumber;
        this.x = x;
        this.y = y;
        this.width = width;
        this.height = height;
        this.hasCrop = hasCrop;
        this.cropL = cropL;
        this.cropT = cropT;
        this.cropR = cropR;
        this.cropB = cropB;
        this.alpha = alpha;
        this.cornerRadius = cornerRadius;
        this.zOrder = zOrder;
        this.opaque = opaque;
        this.hasBgColor = hasBgColor;
        this.bgColorArgb = bgColorArgb;
        this.frameWidth = frameWidth;
        this.frameHeight = frameHeight;
        this.bufferBacked = bufferBacked;
    }

    public static final class CachedBitmap {
        public long frameNumber;
        public Bitmap bitmap;
        // setPixels copies into the bitmap synchronously. Keep one scratch array
        // per live layer, with the same lifetime as the cached bitmap.
        private int[] argb;
        private final int[] size = new int[2];
    }

    public static void drawLayer(Canvas canvas,
                                 HostChildLayer layer,
                                 Map<Long, CachedBitmap> bitmapCache) {
        if (canvas == null || layer == null || layer.width <= 0f || layer.height <= 0f) {
            return;
        }
        int sc = canvas.save();
        try {
            canvas.translate(layer.x, layer.y);
            if (layer.hasCrop && layer.cropR > layer.cropL && layer.cropB > layer.cropT) {
                canvas.clipRect(layer.cropL, layer.cropT, layer.cropR, layer.cropB);
            }
            RectF dst = new RectF(0f, 0f, layer.width, layer.height);
            if (layer.cornerRadius > 0.5f) {
                Path clipPath = new Path();
                clipPath.addRoundRect(dst, layer.cornerRadius, layer.cornerRadius, Path.Direction.CW);
                canvas.clipPath(clipPath);
            }
            if (layer.hasBgColor) {
                Paint bgPaint = new Paint();
                bgPaint.setColor(layer.bgColorArgb);
                if (layer.alpha < 0.999f) {
                    bgPaint.setAlpha(Math.round(bgPaint.getAlpha() * layer.alpha));
                }
                canvas.drawRect(dst, bgPaint);
            }
            if (layer.frameNumber > 0L && layer.frameWidth > 0 && layer.frameHeight > 0) {
                if (layer.bufferBacked && canvas.isHardwareAccelerated() && nativeDrawBuffer(
                        canvas, layer.surfaceId, layer.width, layer.height, layer.alpha)) return;
                Bitmap bmp = obtainLayerBitmap(layer, bitmapCache);
                if (bmp != null && !bmp.isRecycled()) {
                    Paint paint = new Paint(Paint.FILTER_BITMAP_FLAG);
                    paint.setAlpha(Math.max(0, Math.min(255, Math.round(layer.alpha * 255f))));
                    Rect src = new Rect(0, 0, bmp.getWidth(), bmp.getHeight());
                    canvas.drawBitmap(bmp, src, dst, paint);
                }
            }
        } finally {
            canvas.restoreToCount(sc);
        }
    }

    public static void pruneCache(List<HostWindowScene.Layer> windows,
                                  Map<Long, CachedBitmap> bitmapCache) {
        if (bitmapCache == null || bitmapCache.isEmpty()) return;
        Set<Long> activeIds = new HashSet<>();
        for (HostWindowScene.Layer window : windows) {
            for (HostChildLayer l : window.children) {
                if (l != null) activeIds.add(l.surfaceId);
            }
        }
        bitmapCache.entrySet().removeIf(e -> {
            if (!activeIds.contains(e.getKey())) {
                if (e.getValue() != null && e.getValue().bitmap != null && !e.getValue().bitmap.isRecycled()) {
                    e.getValue().bitmap.recycle();
                }
                return true;
            }
            return false;
        });
    }

    public static void clearCache(Map<Long, CachedBitmap> bitmapCache) {
        if (bitmapCache == null) return;
        for (CachedBitmap cb : bitmapCache.values()) {
            if (cb != null && cb.bitmap != null && !cb.bitmap.isRecycled()) {
                cb.bitmap.recycle();
            }
        }
        bitmapCache.clear();
    }

    private static Bitmap obtainLayerBitmap(HostChildLayer layer,
                                            Map<Long, CachedBitmap> bitmapCache) {
        CachedBitmap entry = bitmapCache.get(layer.surfaceId);
        if (entry != null && entry.frameNumber == layer.frameNumber
                && entry.bitmap != null && !entry.bitmap.isRecycled()) {
            return entry.bitmap;
        }
        if (entry == null) {
            entry = new CachedBitmap();
            bitmapCache.put(layer.surfaceId, entry);
        }
        int[] wh = entry.size;
        int[] argb = NativeBridge.nativeReadChildSurfaceArgb(
                layer.surfaceId, entry.frameNumber, entry.argb, wh);
        if (argb == null || wh[0] <= 0 || wh[1] <= 0) {
            return entry.bitmap;
        }
        entry.argb = argb;
        Bitmap bmp;
        if (entry.bitmap != null && !entry.bitmap.isRecycled()
                && entry.bitmap.getWidth() == wh[0] && entry.bitmap.getHeight() == wh[1]
                && entry.bitmap.isMutable()) {
            bmp = entry.bitmap;
            bmp.setPixels(argb, 0, wh[0], 0, 0, wh[0], wh[1]);
        } else {
            if (entry != null && entry.bitmap != null && !entry.bitmap.isRecycled()) {
                entry.bitmap.recycle();
            }
            bmp = Bitmap.createBitmap(wh[0], wh[1], Bitmap.Config.ARGB_8888);
            bmp.setPixels(argb, 0, wh[0], 0, 0, wh[0], wh[1]);
        }
        entry.frameNumber = layer.frameNumber;
        entry.bitmap = bmp;
        return bmp;
    }
}
