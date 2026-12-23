package dev.artlet.window;

import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.RenderNode;
import android.view.View;
import android.view.WindowManager;

import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Map;

/**
 * One presentation, ordered from back to front. Child surfaces are relative to their window,
 * so even a positive-Z SurfaceView stays below the next window. The same ordering is used for
 * software drawing and for recording the hardware scene.
 */
final class HostWindowScene {
    static final class Layer {
        final View view;
        final Object attachInfo;
        final int left;
        final int top;
        final int dim;
        final int alpha;
        final boolean touchable;
        final boolean modal;
        final List<HostChildLayer> children;
        final HostRenderer renderer;
        RenderNode node;
        Bitmap softwareContent;

        Layer(View view, Object attachInfo, int left, int top, WindowManager.LayoutParams attrs,
              List<HostChildLayer> children, HostRenderer renderer) {
            this.view = view;
            this.attachInfo = attachInfo;
            this.left = left;
            this.top = top;
            this.children = children;
            this.renderer = renderer;
            int flags = attrs != null ? attrs.flags : 0;
            this.touchable = (flags & WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE) == 0;
            this.modal = this.touchable && (flags & (WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                    | WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL)) == 0;
            dim = attrs != null && (attrs.flags & WindowManager.LayoutParams.FLAG_DIM_BEHIND) != 0
                    ? toAlpha(attrs.dimAmount) : 0;
            alpha = attrs != null ? toAlpha(attrs.alpha) : 255;
        }

        private static int toAlpha(float value) {
            return Math.max(0, Math.min(255, Math.round(value * 255f)));
        }
    }

    final List<Layer> layers = new ArrayList<>();
    boolean reuseSoftwareContent;

    boolean hasBufferLayer() {
        for (Layer layer : layers) {
            for (HostChildLayer child : layer.children) {
                if (child != null && child.bufferBacked) return true;
            }
        }
        return false;
    }

    void addSystemBar(View view, Object attachInfo, int top, HostRenderer renderer) {
        layers.add(new Layer(view, attachInfo, 0, top, null, Collections.emptyList(), renderer));
    }

    void draw(Canvas canvas, Map<Long, HostChildLayer.CachedBitmap> cache) {
        HostChildLayer.pruneCache(layers, cache);
        for (int i = 0; i < layers.size(); i++) {
            Layer layer = layers.get(i);
            if (layer.dim > 0) canvas.drawColor(Color.argb(layer.dim, 0, 0, 0));
            if (layer.alpha == 0) continue;
            int save = canvas.save();
            try {
                canvas.translate(layer.left, layer.top);
                int width = layer.view.getWidth();
                int height = layer.view.getHeight();
                if (layer.alpha != 255) {
                    canvas.saveLayerAlpha(0, 0, width, height, layer.alpha);
                }
                boolean hasBehind = false;
                for (HostChildLayer child : layer.children) {
                    if (child != null && child.zOrder < 0) {
                        HostChildLayer.drawLayer(canvas, child, cache);
                        hasBehind = true;
                    }
                }
                // Isolate CLEAR (including SurfaceView hole punching) from lower layers.
                // A software window has already applied CLEAR to its own bitmap.
                int content = canvas.getSaveCount();
                if (layer.softwareContent == null && (hasBehind || (i > 0 && layer.alpha == 255))) {
                    canvas.saveLayer(0, 0, width, height, null);
                }
                if (layer.softwareContent != null) {
                    canvas.drawBitmap(layer.softwareContent, 0f, 0f, null);
                } else if (layer.node == null) {
                    layer.view.draw(canvas);
                } else {
                    // Confine elevation reordering to this window.
                    canvas.enableZ();
                    try {
                        canvas.drawRenderNode(layer.node);
                    } finally {
                        canvas.disableZ();
                    }
                }
                canvas.restoreToCount(content);
                for (HostChildLayer child : layer.children) {
                    if (child != null && child.zOrder >= 0) {
                        HostChildLayer.drawLayer(canvas, child, cache);
                    }
                }
            } finally {
                canvas.restoreToCount(save);
            }
        }
    }
}
