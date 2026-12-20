package dev.artlet.cef;

import android.util.SparseArray;
import android.webkit.WebView;
import java.nio.ByteBuffer;

/** Per-view UI state. Confine callbacks to the owning WebView looper. */
final class BrowserDisplay {
    private final WebView view;
    private final SparseArray<Runnable> pending = new SparseArray<>();
    private int serial;
    private float zoom = 1f;
    private String findText;
    private WebView.FindListener listener;
    private int active, matches;
    private boolean initialSearch;
    private Channel channel;

    BrowserDisplay(WebView view) { this.view = view; }

    void attach(Channel channel) {
        this.channel = channel;
        if (zoom != 1f) applyZoom();
    }

    void close() {
        pending.clear();
        channel = null;
        findText = null;
        listener = null;
    }

    float zoom() { return zoom; }
    boolean canZoom(boolean in) { return in ? zoom < 5f : zoom > .25f; }

    boolean zoom(float factor) {
        if (!Float.isFinite(factor) || factor <= 0) return false;
        float previous = zoom;
        zoom = Math.max(.25f, Math.min(5f, zoom * factor));
        if (previous == zoom) return false;
        if (channel != null) {
            applyZoom();
            view.getWebViewClient().onScaleChanged(view, previous, zoom);
        }
        return true;
    }

    private void applyZoom() { channel.post('z', Math.round(zoom * 10000)); }

    void find(String query, WebView.FindListener callback) {
        active = matches = 0;
        initialSearch = true;
        listener = callback;
        findText = query;
        if (channel != null) channel.post('s', query == null ? "" : query, 0);
        if ((channel == null || query == null || query.isEmpty()) && callback != null) {
            callback.onFindResultReceived(0, 0, true);
        }
    }
    void next(boolean forward) {
        if (channel != null && findText != null && !findText.isEmpty())
            channel.post('s', findText, forward ? 1 : -1);
    }

    void result(ByteBuffer input) {
        int count = input.getInt(), ordinal = input.getInt();
        if (count >= 0) matches = count;
        if (ordinal >= 0) active = Math.max(0, ordinal - 1);
        boolean done = input.get() != 0;
        if (done && initialSearch) {
            initialSearch = false;
            // Chromium may finish counting before selecting any match.
            if (matches > 0 && ordinal == 0) {
                next(true);
                return;
            }
        }
        if (listener != null) listener.onFindResultReceived(active, matches, done);
    }

    boolean awaitPaint(Runnable completion) {
        if (channel == null) return false;
        pending.put(++serial, completion);
        channel.post('v', serial);
        return true;
    }

    void painted(int revision) {
        // OSR coalesces frames. A later frame also satisfies earlier requests.
        while (pending.size() > 0 && pending.keyAt(0) <= revision) {
            Runnable callback = pending.valueAt(0);
            pending.removeAt(0);
            callback.run();
        }
    }
}
