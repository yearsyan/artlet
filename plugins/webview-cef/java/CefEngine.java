package dev.artlet.cef;

import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Rect;
import android.net.Uri;
import android.os.Handler;
import android.os.Message;
import android.util.Base64;
import android.util.SparseArray;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputConnection;
import android.view.View;
import android.webkit.ValueCallback;
import android.webkit.WebChromeClient;
import android.webkit.WebSettings;
import android.webkit.WebView;
import android.webkit.WebViewClient;

import dev.artlet.webview.WebEngine;

import java.io.File;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;

/** A windowless browser in the application profile or an isolated private context. */
final class CefEngine implements WebEngine, Channel.Listener, View.OnAttachStateChangeListener {
    private final Host host;
    private final Messaging messages;
    private final WebView view;
    private final File program;
    private Channel channel;
    private BrowserInput input;
    private WebResources resources;
    private final BrowserDisplay display;
    private BrowserHistory history = BrowserHistory.EMPTY;
    private String commitUrl;
    private BrowserCookies cookies;
    private final Runnable poll = this::pollCookies;
    private JavascriptBridge bridge;
    private boolean recreate;
    private int sessionSettings;
    private String sessionPreferences, userAgent;
    private final Runnable expire = this::expireDetached;
    private final Handler handler;
    private final SparseArray<ValueCallback<String>> scripts = new SparseArray<>();
    private int nextId;
    private int autoWidth, autoLimit, contentHeight, contentWidth;
    private int scrollX, scrollY;
    private final PageNodes nodes = new PageNodes();
    private final float density;
    private final Rect destination = new Rect();
    private Bitmap image;
    private int[] pixels;
    private String url, original, title;
    private String document;
    private Request customLoad;
    private int submission;
    private int progress;
    private boolean back, forward, closed;

    CefEngine(Host host, File program) {
        this.host = host;
        messages = host.messaging();
        view = host.view();
        display = new BrowserDisplay(view);
        density = view.getResources().getDisplayMetrics().density;
        view.setWillNotDraw(false);
        handler = new Handler(view.getWebViewLooper());
        this.program = program;
        view.addOnAttachStateChangeListener(this);
    }

    private void open() {
        if (channel != null) return;
        recreate = false;
        bridge = new JavascriptBridge(host.javascriptInterfaces());
        channel = new Channel(handler, this, program, view.getSettings().getMediaPlaybackRequiresUserGesture());
        input = new BrowserInput(view, channel);
        resources = new WebResources();
        sessionSettings = settingsFlags();
        int scale = Math.round(density * 1000);
        userAgent = view.getSettings().getUserAgentString();
        sessionPreferences = preferences(view.getSettings());
        channel.post('I', userAgent.replace('\0', ' ') + '\0' + bridge.description()
                + '\0' + view.getContext().getPackageCodePath() + '\0' + sessionPreferences,
                sessionSettings, scale);
        messageBindingsChanged();
        cookies = new BrowserCookies(handler, view, channel);
        display.attach(channel);
        resize(view.getWidth(), view.getHeight());
        if (autoLimit != 0) channel.post('M', autoWidth, autoLimit);
        view.requestLayout();
        lifecycleChanged();
    }

    private void expireDetached() {
        if (!view.isAttachedToWindow()) releaseSession();
    }

    @Override public void onViewDetachedFromWindow(View v) {
        // Some apps drop their WebView without calling destroy(). Keep transient
        // reparenting cheap but don't let the reader thread pin a dead Activity.
        handler.postDelayed(expire, 1500);
    }

    @Override public void onViewAttachedToWindow(View v) {
        handler.removeCallbacks(expire);
        if (channel == null && !closed && url != null && (document != null || !web(url) || online())) {
            if (customLoad != null) reloadCustom();
            else {
                open();
                navigate();
            }
        }
    }

    // CEF sees an initial LoadURL before the network layer attaches the
    // Android POST. Never let its default reload turn that form into a GET.
    private void reloadCustom() {
        Request request = customLoad;
        if (request.kind != Kind.POST) {
            load(request);
            return;
        }
        int version = ++submission;
        Handler decision = new Handler(view.getWebViewLooper(), message -> {
            if (!closed && customLoad == request && submission == version) {
                ++submission;
                if (message.what == 1) load(request);
            }
            return true;
        });
        view.getWebViewClient().onFormResubmission(view, decision.obtainMessage(0),
                decision.obtainMessage(1));
    }

    private void navigate() {
        if (document != null) channel.post('D', document);
        else channel.post('L', url);
    }

    private int settingsFlags() {
        WebSettings settings = view.getSettings();
        return (settings.getJavaScriptEnabled() ? Channel.SCRIPT : 0)
                | (settings.getDomStorageEnabled() ? Channel.DOM_STORAGE : 0)
                | (settings.getLoadsImagesAutomatically() ? 0 : Channel.BLOCK_IMAGES)
                | (view.isPrivateBrowsingEnabled() ? Channel.PRIVATE : 0);
    }

    private String preferences(WebSettings settings) {
        try {
            return new org.json.JSONObject()
                    .put("standard", settings.getStandardFontFamily())
                    .put("fixed", settings.getFixedFontFamily())
                    .put("serif", settings.getSerifFontFamily())
                    .put("sansSerif", settings.getSansSerifFontFamily())
                    .put("cursive", settings.getCursiveFontFamily())
                    .put("fantasy", settings.getFantasyFontFamily())
                    .put("defaultSize", settings.getDefaultFontSize())
                    .put("fixedSize", settings.getDefaultFixedFontSize())
                    .put("minSize", settings.getMinimumFontSize())
                    .put("minLogical", settings.getMinimumLogicalFontSize())
                    .put("encoding", settings.getDefaultTextEncodingName()).toString();
        } catch (org.json.JSONException invalid) {
            throw new IllegalArgumentException(invalid);
        }
    }

    private boolean online() {
        return host.networkAvailable() && !view.getSettings().getBlockNetworkLoads();
    }

    private static boolean web(String address) {
        return address != null && (address.startsWith("https://") || address.startsWith("http://"));
    }

    private static boolean fileUrl(String address) {
        return address != null && address.startsWith("file:///");
    }

    @Override public boolean load(Request r) {
        if (closed) return false;
        boolean custom = r.kind == Kind.POST || WebResources.hasHeaders(r.headers);
        if (custom && !web(r.url)) return false;
        String address = r.url;
        String inline = null;
        if (r.kind == Kind.URL && address != null && address.regionMatches(true, 0, "javascript:", 0, 11)) {
            evaluateJavascript(address.substring(11), null);
            return true;
        }
        if (r.kind == Kind.DATA || r.kind == Kind.DATA_WITH_BASE_URL) {
            if (r.data == null) return false;
            String type = (r.mimeType == null || r.mimeType.isEmpty()) ? "text/html" : r.mimeType;
            if (!type.matches("[a-zA-Z0-9.+-]+/[a-zA-Z0-9.+-]+")) return false;
            if (r.kind == Kind.DATA_WITH_BASE_URL && r.url != null && r.url.indexOf('\0') < 0
                    && ((web(r.url) && Uri.parse(r.url).getHost() != null) || fileUrl(r.url))) {
                // Android treats the body as literal text for a non-data base.
                // Respond in memory to this main-frame request, preserving the
                // origin, relative resources, referrer and same-origin policy.
                inline = address + '\0' + type + '\0' + r.data;
            } else {
                boolean base64 = "base64".equalsIgnoreCase(r.encoding)
                        && (r.kind == Kind.DATA || (r.url != null && r.url.startsWith("data:")));
                String data = base64 ? r.data : Base64.encodeToString(r.data.getBytes(StandardCharsets.UTF_8),
                        Base64.NO_WRAP);
                address = "data:" + type + ";charset=utf-8;base64," + data;
            }
        } else if (!web(address) && !"about:blank".equals(address)
                && (address == null || (!address.startsWith("file:///android_asset/")
                        && !(fileUrl(address) && WebResources.intercepts(view))))) {
            if (address == null) return false;
            return reject(address, WebViewClient.ERROR_UNSUPPORTED_SCHEME, "Unsupported URL scheme");
        }
        if (address.indexOf('\0') >= 0 || (web(address) && Uri.parse(address).getHost() == null)) {
            return reject(address, WebViewClient.ERROR_BAD_URL, "Invalid URL");
        }
        if (inline == null && web(address) && !online()) {
            return reject(address, WebViewClient.ERROR_CONNECT, "Network unavailable");
        }
        if ((inline == null ? address : inline).length() > 2 * 1024 * 1024 - 16) {
            return reject(address, WebViewClient.ERROR_BAD_URL, "Page exceeds WebView size limit");
        }
        if (channel != null && (recreate || sessionSettings != settingsFlags()
                || !userAgent.equals(view.getSettings().getUserAgentString())
                || !sessionPreferences.equals(preferences(view.getSettings())))) releaseSession();
        open();
        cookies.sync();
        if (custom) {
            try {
                WebResources.load(channel, r);
            } catch (IllegalArgumentException invalid) {
                return reject(address, WebViewClient.ERROR_BAD_URL, "Invalid request");
            }
        }
        ++submission;
        original = url = address;
        progress = 0;
        document = inline;
        customLoad = custom ? r : null;
        if (!custom) navigate();
        return true;
    }

    private boolean reject(String address, int code, String description) {
        handler.post(() -> {
            if (!closed) WebCallbacks.failed(view, address, code, description);
        });
        return true;
    }

    @Override public void evaluateJavascript(String script, ValueCallback<String> result) {
        if (closed || script == null || script.length() > 1024 * 1024
                || !view.getSettings().getJavaScriptEnabled()) {
            if (result != null) handler.post(() -> result.onReceiveValue("null"));
            return;
        }
        open();
        int id = result == null ? 0 : ++nextId;
        if (result != null) {
            scripts.put(id, result);
            // The target renderer can be replaced by a cross-site navigation.
            handler.postDelayed(() -> finishScript(id, "null"), 5000);
        }
        cookies.sync();
        channel.post('J', script, id);
    }

    private void finishScript(int id, String value) {
        ValueCallback<String> result = scripts.get(id);
        if (result != null) {
            scripts.remove(id);
            result.onReceiveValue(value);
        }
    }

    @Override public String url() { return url; }
    @Override public String originalUrl() { return original; }
    @Override public String title() { return title; }
    @Override public int progress() { return progress; }
    @Override public void reload() {
        if (customLoad != null) {
            reloadCustom();
            return;
        }
        if (channel == null) return;
        cookies.sync();
        if (document != null) navigate();
        else channel.post('A');
    }
    @Override public void stopLoading() { if (channel != null) channel.post('Z'); }
    private void pollCookies() {
        if (channel == null || host.paused()) return;
        channel.post('p');
        handler.postDelayed(poll, 750);
    }

    @Override public void lifecycleChanged() {
        if (channel == null) return;
        cookies.sync();
        int flags = WebResources.options(view, host.downloadListener() != null);
        channel.post('V', host.paused() ? 1 : 0, online() ? 1 : 0, flags);
        handler.removeCallbacks(poll);
        if (!host.paused()) handler.postDelayed(poll, 750);
    }
    @Override public void settingsChanged() { lifecycleChanged(); }

    @Override public void messageBindingsChanged() {
        if (channel != null && messages != null) channel.post('Y', "!" + messages.bindings());
    }

    @Override public void postWebMessage(String packet, byte[] body) {
        if (channel != null && view.getSettings().getJavaScriptEnabled()) channel.binary('Y', packet, body);
    }

    private void webMessage(ByteBuffer data) {
        if (messages == null || !view.getSettings().getJavaScriptEnabled()) return;
        // frame NUL token NUL event [NUL unencoded message body]
        int start = data.position(), separators = 0;
        while (data.hasRemaining()) {
            if (data.get() == 0 && ++separators == 3) {
                String header = new String(data.array(), start, data.position() - start - 1, StandardCharsets.UTF_8);
                byte[] body = new byte[data.remaining()];
                data.get(body);
                messages.receive(header, body);
                return;
            }
        }
        data.position(start);
        messages.receive(text(data));
    }

    @Override public void interfacesChanged() {
        // Replace the document bindings on the next load. Revoke the old
        // dispatch table immediately so removed methods cannot still be called.
        if (bridge != null) {
            bridge.revokeChanged(host.javascriptInterfaces());
            recreate = true;
        }
    }
    @Override public boolean canGo(int steps) {
        if (history.getSize() > 0) return history.target(steps) != null;
        return steps == -1 ? back : steps == 1 && forward;
    }

    @Override public void go(int steps) {
        if (channel == null || !canGo(steps) || steps == 0) return;
        customLoad = null;
        document = null;
        if (steps == -1 || steps == 1) channel.post(steps == -1 ? 'B' : 'N');
        else channel.post('g', history.target(steps).getId());
    }

    @Override public BrowserHistory history() { return history; }
    @Override public void clearHistory() {
        history = history.cleared();
        back = forward = false;
        if (channel != null) channel.post('h');
    }
    @Override public void clearCache(boolean disk) {
        if (channel != null) channel.post('c');
    }
    @Override public boolean visualState(Runnable callback) { return display.awaitPaint(callback); }
    @Override public float scale() { return display.zoom(); }
    @Override public boolean canZoom(boolean in) { return display.canZoom(in); }
    @Override public boolean zoomBy(float factor) { return display.zoom(factor); }
    @Override public void find(String query, WebView.FindListener listener) { display.find(query, listener); }
    @Override public void findNext(boolean forward) { display.next(forward); }
    @Override public boolean page(boolean down, boolean end) {
        if (channel == null) return false;
        if (contentHeight > 0 && !view.canScrollVertically(down ? 1 : -1)) return false;
        int distance = end ? 1000000 : Math.max(1, Math.round(view.getHeight() * .9f));
        channel.post('W', 1, 1, 0, down ? -distance : distance);
        return true;
    }

    @Override public int measureHeight(int width, int limit) {
        if (autoWidth != width || autoLimit != limit) {
            autoWidth = width;
            autoLimit = limit;
            if (channel != null) channel.post('M', width, limit);
        }
        if (limit == 0) return -1;
        return Math.min(limit, Math.max(1, Math.round(contentHeight * density)));
    }

    @Override public int contentHeight() { return contentHeight; }
    @Override public int contentWidth() { return contentWidth; }
    @Override public WebView.HitTestResult hitTest() { return nodes.hitTest(); }
    @Override public boolean requestNode(String method, Message response) {
        return channel != null && nodes.request(channel, handler, method, response);
    }

    @Override public void scrollChanged(int x, int y) {
        if (channel == null || (x == scrollX && y == scrollY)) return;
        channel.post('W', 1, 1, scrollX - x, scrollY - y);
    }

    private void layout(String message) {
        try {
            org.json.JSONObject data = new org.json.JSONObject(message);
            org.json.JSONObject size = data.getJSONObject("cssContentSize");
            org.json.JSONObject viewport = data.getJSONObject("cssLayoutViewport");
            contentWidth = (int) Math.ceil(size.getDouble("width"));
            if (autoLimit == 0) contentHeight = (int) Math.ceil(size.getDouble("height"));
            float factor = density * display.zoom();
            scrollX = Math.round((float) viewport.getDouble("pageX") * factor);
            scrollY = Math.round((float) viewport.getDouble("pageY") * factor);
            view.scrollTo(scrollX, scrollY);
        } catch (org.json.JSONException ignored) {
            // A navigation can invalidate the old layout while Chromium measures it.
        }
    }

    @Override public void resize(int width, int height) {
        if (channel != null && width > 0 && height > 0) channel.post('R', width, height);
    }

    private static String text(ByteBuffer data) {
        return new String(data.array(), data.position(), data.remaining(), StandardCharsets.UTF_8);
    }

    @Override public void message(ByteBuffer data) {
        if (closed) return;
        WebChromeClient chrome = view.getWebChromeClient();
        switch (data.get()) {
            case 'K': cookies.received(data.getInt(), text(data)); break;
            case 'f': input.focus(text(data)); break;
            case 'B':
                int call = data.getInt();
                if (view.getSettings().getJavaScriptEnabled()) bridge.invoke(channel, call, text(data));
                else channel.post('b', "", call);
                break;
            case 'Y':
                webMessage(data);
                break;
            case 'J':
                finishScript(data.getInt(), text(data));
                break;
            case 'M': {
                int height = data.getInt();
                if (autoLimit > 0 && height > 0 && contentHeight != height) {
                    contentHeight = height;
                    view.requestLayout();
                }
                break;
            }
            case 'n':
                nodes.images(data.getInt(), data.get() != 0);
                break;
            case 'l':
                layout(text(data));
                break;
            case 'F':
                paint(data);
                break;
            case 's':
                display.result(data);
                break;
            case 'h':
                try { history = new BrowserHistory(text(data)); }
                catch (org.json.JSONException ignored) { /* Keep the last committed snapshot. */ }
                break;
            case 'u':
                view.getWebViewClient().doUpdateVisitedHistory(view, url, data.get() != 0);
                break;
            case 'H':
                back = data.get() != 0;
                forward = data.get() != 0;
                break;
            case 'o':
                // Never transfer an app's headers, POST data, or inline document to a link or redirect.
                customLoad = null;
                document = null;
                ++submission;
                if (data.hasRemaining()) original = text(data);
                break;
            case 'U':
                url = text(data);
                break;
            case 'S':
                input.focus("");
                url = text(data);
                if (!url.equals(original) && !url.equals(original + "/")) document = null;
                nodes.reset();
                commitUrl = url;
                title = null;
                view.getWebViewClient().onPageStarted(view, url, null);
                break;
            case 'E':
                url = text(data);
                if ("1".equals(System.getenv("ARTLET_WEBVIEW_DIAGNOSTICS"))) {
                    System.err.println("[Artlet][CEF] page finished");
                }
                view.getWebViewClient().onPageFinished(view, url);
                break;
            case 'T':
                String updated = text(data);
                if (!updated.equals(title)) {
                    title = updated;
                    if (chrome != null) chrome.onReceivedTitle(view, title);
                }
                break;
            case 'P':
                progress = data.get() & 255;
                if (chrome != null) chrome.onProgressChanged(view, progress);
                break;
            case 'd':
                ChromeEvents.deliver(view, channel, host.downloadListener(), text(data));
                break;
            case '!': {
                if (messages != null) messages.reset();
                boolean crash = data.get() != 0;
                int priority = view.getRendererRequestedPriority();
                boolean handled = view.getWebViewClient().onRenderProcessGone(view,
                        new android.webkit.RenderProcessGoneDetail() {
                            @Override public boolean didCrash() { return crash; }
                            @Override public int rendererPriorityAtExit() { return priority; }
                        });
                if (handled) destroy();
                break;
            }
            case 'R':
                resources.request(view, channel, text(data));
                break;
            case 'Q':
                WebCallbacks.dispatch(view, channel, true, text(data));
                break;
            case 'X':
                WebCallbacks.dispatch(view, channel, false, text(data));
                break;
        }
    }

    @Override public void disconnected() {
        if (closed) return;
        System.err.println("[Artlet][CEF] browser disconnected");
        destroy();
        WebCallbacks.failed(view, url, WebViewClient.ERROR_UNKNOWN, "Browser disconnected");
    }

    private void paint(ByteBuffer data) {
        int w = data.getInt(), h = data.getInt(), revision = data.getInt();
        if (w < 1 || h < 1 || (long) w * h * 4 != data.remaining()) return;
        // Opaque BGRA from CEF is an Android ARGB color when read little-endian.
        if (image == null || image.getWidth() != w || image.getHeight() != h) {
            image = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
            pixels = new int[w * h];
        }
        data.order(ByteOrder.LITTLE_ENDIAN).asIntBuffer().get(pixels);
        image.setPixels(pixels, 0, w, 0, 0, w, h);
        view.invalidate();
        if (commitUrl != null) {
            String address = commitUrl;
            commitUrl = null;
            view.getWebViewClient().onPageCommitVisible(view, address);
        }
        display.painted(revision);
    }

    @Override public void draw(Canvas canvas) {
        if (image != null) {
            // Android offsets the canvas by the scroll position. CEF has
            // already applied that offset to its viewport pixels.
            int x = view.getScrollX(), y = view.getScrollY();
            destination.set(x, y, x + view.getWidth(), y + view.getHeight());
            canvas.drawBitmap(image, null, destination, null);
        }
    }

    @Override public boolean textEditor() { return input != null && input.editable(); }
    @Override public InputConnection inputConnection(EditorInfo info) {
        return input == null ? null : input.connect(info);
    }
    @Override public boolean key(KeyEvent event) {
        return input != null && input.sendKeyEvent(event);
    }

    @Override public boolean touch(MotionEvent event) {
        if (channel == null) return false;
        int x = Math.round(event.getX()), y = Math.round(event.getY());
        switch (event.getActionMasked()) {
            case MotionEvent.ACTION_DOWN:
                nodes.touch(this, x, y, density * display.zoom());
                if (view.getParent() != null) view.getParent().requestDisallowInterceptTouchEvent(true);
                // Fall through. Let Chromium distinguish taps, DOM drags and page scrolling.
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_MOVE:
            case MotionEvent.ACTION_CANCEL:
                channel.post('T', event.getActionMasked(), x, y);
                return true;
            case MotionEvent.ACTION_SCROLL:
                channel.post('W', x, y, Math.round(event.getAxisValue(MotionEvent.AXIS_HSCROLL) * 80),
                        Math.round(event.getAxisValue(MotionEvent.AXIS_VSCROLL) * 80));
                return true;
            default: return false;
        }
    }

    @Override public void destroy() {
        closed = true;
        customLoad = null;
        view.removeOnAttachStateChangeListener(this);
        handler.removeCallbacksAndMessages(null);
        releaseSession();
    }

    private void releaseSession() {
        if (channel == null) return;
        back = forward = false;
        image = null;
        pixels = null;
        handler.removeCallbacks(poll);
        display.close();
        nodes.close();
        history = BrowserHistory.EMPTY;
        commitUrl = null;
        resources.close();
        resources = null;
        cookies.close();
        cookies = null;
        input.focus("");
        input = null;
        bridge.close();
        bridge = null;
        if (messages != null) messages.reset();
        channel.close();
        channel = null;
        while (scripts.size() > 0) finishScript(scripts.keyAt(0), "null");
    }
}
