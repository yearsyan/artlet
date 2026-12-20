package dev.artlet.cef;

import android.os.Handler;
import android.webkit.CookieManager;
import android.webkit.WebView;
import dev.artlet.webview.WebEngine.Cookie;
import dev.artlet.webview.WebEngine.CookieStore;
import org.json.JSONArray;
import org.json.JSONException;

import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.concurrent.atomic.AtomicInteger;

/** Ordinary views share one Chromium cookie manager. Private contexts never
 * import or export cookies. Android's encrypted store owns cold starts. */
final class BrowserCookies {
    private static final AtomicInteger normalViews = new AtomicInteger();
    private final boolean firstView;
    private final Handler ui;
    private final Channel channel;
    private final WebView view;
    private final CookieManager manager = CookieManager.getInstance();
    private final CookieStore store;
    private final Runnable update = this::sync;
    private final Runnable observer = this::schedule;
    private Map<String, Cookie> mirror = Collections.emptyMap();
    private int version;
    private int policy = -1;
    private long generation;
    private boolean closed;

    BrowserCookies(Handler ui, WebView view, Channel channel) {
        this.ui = ui;
        this.view = view;
        this.channel = channel;
        store = !view.isPrivateBrowsingEnabled() && manager instanceof CookieStore
                ? (CookieStore) manager : null;
        firstView = store != null && normalViews.getAndIncrement() == 0;
        if (store != null) {
            generation = store.clearGeneration();
            store.observe(observer);
        }
        sync();
    }

    private void schedule() {
        ui.removeCallbacks(update);
        ui.post(update);
    }

    private static JSONArray record(Cookie c, boolean remove) {
        return new JSONArray().put(c.domain).put(c.path).put(c.name).put(remove ? "" : c.value)
                .put(c.secure).put(c.httpOnly).put(c.sameSite).put(remove ? 1 : c.expires);
    }

    void sync() {
        if (closed) return;
        boolean accept = manager.acceptCookie();
        int flags = (accept ? 1 : 0) | (manager.acceptThirdPartyCookies(view) ? 2 : 0);
        long clear = store == null ? 0 : store.clearGeneration();
        // There is no observer while the last page is closed. A session or
        // cookie may have been removed in that interval. Never clear the live
        // context just because a second view joins it.
        boolean reset = (firstView && policy == -1) || clear != generation
                || (policy != -1 && (flags & 1) != (policy & 1));
        Map<String, Cookie> desired = store != null && accept ? store.snapshot() : Collections.emptyMap();
        if (!reset && flags == policy && desired.equals(mirror)) return;
        JSONArray changes = new JSONArray();
        if (!reset) {
            for (Cookie old : mirror.values()) {
                if (!desired.containsKey(old.key())) changes.put(record(old, true));
            }
        }
        for (Cookie c : desired.values()) {
            if (reset || !c.equals(mirror.get(c.key()))) changes.put(record(c, false));
        }
        policy = flags;
        generation = clear;
        mirror = desired;
        channel.post('K', changes.toString(), ++version, flags, reset ? 1 : 0);
    }

    void received(int revision, String json) {
        if (closed || store == null || revision != version || !manager.acceptCookie()
                || generation != store.clearGeneration()) return;
        Map<String, Cookie> current = new LinkedHashMap<>();
        try {
            JSONArray records = new JSONArray(json);
            for (int i = 0; i < records.length(); ++i) {
                JSONArray r = records.getJSONArray(i);
                Cookie c = new Cookie(r.getString(0), r.getString(1), r.getString(2), r.getString(3),
                        r.getBoolean(4), r.getBoolean(5), r.getInt(6), r.getLong(7));
                current.put(c.key(), c);
            }
        } catch (JSONException invalid) {
            return;
        }
        if (!mirror.equals(current)) {
            store.merge(generation, mirror, current);
            mirror = current;
            sync();
        }
    }

    void close() {
        if (closed) return;
        closed = true;
        if (store != null) {
            normalViews.decrementAndGet();
            store.unsubscribe(observer);
        }
        ui.removeCallbacks(update);
    }
}
