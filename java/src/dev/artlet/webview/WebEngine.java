package dev.artlet.webview;

import android.graphics.Canvas;
import android.os.Message;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputConnection;
import android.webkit.DownloadListener;
import android.webkit.ValueCallback;
import android.webkit.WebView;
import android.webkit.WebBackForwardList;

import java.io.File;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.Map;

/**
 * Host plugin API v1. One factory per process, one engine per WebView.
 * Calls and callbacks run on the owning WebView's thread. Implementations must
 * hand blocking work to their own workers and drop late events after destroy.
 */
public interface WebEngine {
    int API_VERSION = 1;

    interface Factory {
        WebEngine create(Host host, File pluginDirectory) throws Exception;
        default void initialize(File pluginDirectory, File profile) throws Exception {}
        default SiteStorage storage() { return null; }
        default void shutdown() {}
    }

    /** Regular profile only. A null origin selects all sites. */
    interface SiteStorage {
        void query(String origin, ValueCallback<Map<String, Site>> callback);
        void clear(String origin);
    }

    final class Site {
        public final long quota, usage;
        public Site(long quota, long usage) {
            this.quota = quota;
            this.usage = usage;
        }
    }

    /** Optional process cookie exchange. A leading dot denotes a domain cookie. */
    interface CookieStore {
        Map<String, Cookie> snapshot();
        long clearGeneration();
        void merge(long generation, Map<String, Cookie> baseline, Map<String, Cookie> current);
        void observe(Runnable change);
        void unsubscribe(Runnable change);
    }

    final class Cookie {
        public final String domain, path, name, value;
        public final boolean secure, httpOnly;
        public final int sameSite;  // 0 unspecified, 1 None, 2 Lax, 3 Strict
        public final long expires;  // Unix milliseconds, 0 for a session cookie

        public Cookie(String domain, String path, String name, String value,
                      boolean secure, boolean httpOnly, int sameSite, long expires) {
            this.domain = domain;
            this.path = path;
            this.name = name;
            this.value = value;
            this.secure = secure;
            this.httpOnly = httpOnly;
            this.sameSite = sameSite;
            this.expires = expires;
        }

        public String key() { return domain + '\0' + path + '\0' + name; }

        @Override public boolean equals(Object other) {
            if (!(other instanceof Cookie)) return false;
            Cookie c = (Cookie) other;
            return domain.equals(c.domain) && path.equals(c.path) && name.equals(c.name)
                    && value.equals(c.value) && secure == c.secure && httpOnly == c.httpOnly
                    && sameSite == c.sameSite && expires == c.expires;
        }

        @Override public int hashCode() { return key().hashCode(); }
    }

    /** Optional per-document message transport. All events run on the WebView looper. */
    interface Messaging {
        String bindings();
        void receive(String packet);
        default void receive(String packet, byte[] body) { receive(packet); }
        void reset();
    }

    interface Host {
        default Messaging messaging() { return null; }
        WebView view();
        Map<String, Object> javascriptInterfaces();
        DownloadListener downloadListener();
        boolean networkAvailable();
        boolean paused();
    }

    enum Kind { URL, POST, DATA, DATA_WITH_BASE_URL }

    final class Request {
        public final Kind kind;
        public final String url;
        public final Map<String, String> headers;
        public final byte[] body;
        public final String data;
        public final String mimeType;
        public final String encoding;
        public final String historyUrl;

        Request(Kind kind, String url, Map<String, String> headers, byte[] body,
                String data, String mimeType, String encoding, String historyUrl) {
            this.kind = kind;
            this.url = url;
            this.headers = sanitizeHeaders(headers);
            this.body = body == null ? null : body.clone();
            this.data = data;
            this.mimeType = mimeType;
            this.encoding = encoding;
            this.historyUrl = historyUrl;
        }

        private static Map<String, String> sanitizeHeaders(Map<String, String> headers) {
            if (headers == null || headers.isEmpty()) return Collections.emptyMap();
            Map<String, String> copy = new LinkedHashMap<>();
            for (Map.Entry<String, String> entry : headers.entrySet()) {
                if (entry.getKey() != null && entry.getValue() != null) {
                    copy.put(entry.getKey(), entry.getValue());
                }
            }
            return copy.isEmpty() ? Collections.emptyMap() : Collections.unmodifiableMap(copy);
        }
    }

    // Return false to let the host deliver a single unsupported-navigation error.
    boolean load(Request request);
    void evaluateJavascript(String script, ValueCallback<String> result);
    void destroy();

    default void settingsChanged() {}
    default void interfacesChanged() {}
    default void messageBindingsChanged() {}
    default void postWebMessage(String packet) {}
    default void postWebMessage(String packet, byte[] body) { postWebMessage(packet); }
    default void lifecycleChanged() {}
    default void stopLoading() {}
    default void reload() {}
    default void clearHistory() {}
    default WebBackForwardList history() { return null; }
    default boolean visualState(Runnable callback) { return false; }
    default float scale() { return 1f; }
    default boolean canZoom(boolean in) { return false; }
    default boolean zoomBy(float factor) { return false; }
    default void find(String text, WebView.FindListener listener) {
        if (listener != null) listener.onFindResultReceived(0, 0, true);
    }
    default void findNext(boolean forward) {}
    default boolean page(boolean down, boolean end) { return false; }
    default void clearCache(boolean includeDiskFiles) {}
    default String url() { return null; }
    default String originalUrl() { return url(); }
    default String title() { return null; }
    default int progress() { return 0; }
    default boolean canGo(int steps) { return false; }
    default void go(int steps) {}
    /** Supply a desired height in physical pixels for non-exact Android layouts.
     * A zero limit disables auto-sizing, -1 leaves the superclass result intact. */
    default int measureHeight(int width, int limit) { return -1; }
    default int contentHeight() { return 0; }
    default int contentWidth() { return 0; }
    default void scrollChanged(int x, int y) {}
    default WebView.HitTestResult hitTest() { return null; }
    default boolean requestNode(String method, Message response) { return false; }
    default void resize(int width, int height) {}
    default void draw(Canvas canvas) {}
    default boolean touch(MotionEvent event) { return false; }
    default boolean textEditor() { return false; }
    default InputConnection inputConnection(EditorInfo info) { return null; }
    default boolean key(KeyEvent event) { return false; }
}
