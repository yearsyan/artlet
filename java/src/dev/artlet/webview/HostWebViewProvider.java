package dev.artlet.webview;

import android.graphics.Canvas;
import android.graphics.drawable.ColorDrawable;
import android.net.Uri;
import android.os.Looper;
import android.os.Message;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.inputmethod.EditorInfo;
import android.view.textclassifier.TextClassifier;
import android.webkit.DownloadListener;
import android.webkit.ValueCallback;
import android.webkit.WebBackForwardList;
import android.webkit.WebChromeClient;
import android.webkit.WebHistoryItem;
import android.webkit.WebMessage;
import android.webkit.WebView;
import android.webkit.WebViewClient;
import android.webkit.WebViewDatabase;
import android.webkit.WebViewRenderProcessClient;

import java.lang.reflect.InvocationHandler;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Map;
import java.util.Set;
import java.util.function.Consumer;
import java.util.function.Function;

import dev.artlet.services.TelemetryLog;

import static dev.artlet.webview.WebEngine.Kind;

/** Adapts the hidden AOSP WebViewProvider interfaces to a per-view engine session. */
final class HostWebViewProvider implements InvocationHandler, WebEngine.Host {
    private final WebEngineLoader loader;
    private final WebView owner;
    private final Object access;
    private final HostWebSettings settings;
    private final WebMessageRouter messages;
    private final Map<String, Object> interfaces = new HashMap<>();
    private final Set<ScriptResult> pending = new HashSet<>();
    private Object viewDelegate;
    private Object scrollDelegate;
    private WebViewClient client = new WebViewClient();
    private WebChromeClient chrome;
    private WebViewRenderProcessClient renderer;
    private DownloadListener download;
    private WebView.FindListener find;
    private TextClassifier classifier = TextClassifier.NO_OP;
    private boolean online = true;
    private boolean paused;
    private boolean privateBrowsing;
    private boolean destroyed;
    private int priority = WebView.RENDERER_PRIORITY_IMPORTANT;
    private boolean waivePriority;
    private int initialScale;
    private WebEngine engine = NullEngine.INSTANCE;
    private boolean opened;

    HostWebViewProvider(WebEngineLoader loader, WebView owner, Object access) {
        this.loader = loader;
        this.owner = owner;
        this.access = access;
        messages = new WebMessageRouter(owner, (packet, bytes) -> send(e -> e.postWebMessage(packet, bytes)),
                () -> send(WebEngine::messageBindingsChanged));
        settings = new HostWebSettings(owner.getContext().getApplicationInfo().targetSdkVersion);
    }

    Object proxy(ClassLoader cl) throws ReflectiveOperationException {
        Class<?> provider = Class.forName("android.webkit.WebViewProvider");
        viewDelegate = Proxy.newProxyInstance(cl, new Class<?>[]{
                Class.forName("android.webkit.WebViewProvider$ViewDelegate")}, this::viewCall);
        scrollDelegate = Proxy.newProxyInstance(cl, new Class<?>[]{
                Class.forName("android.webkit.WebViewProvider$ScrollDelegate")},
                this::scrollCall);
        return Proxy.newProxyInstance(cl, new Class<?>[]{provider}, this);
    }

    @Override public WebMessageRouter messaging() { return messages; }
    @Override public WebView view() { return owner; }
    @Override public boolean paused() { return paused; }
    @Override public boolean networkAvailable() { return online; }
    @Override public DownloadListener downloadListener() { return download; }
    @Override public Map<String, Object> javascriptInterfaces() {
        return Collections.unmodifiableMap(new HashMap<>(interfaces));
    }

    private void open() {
        if (opened || destroyed) return;
        opened = true;
        engine = loader.open(this);
        if (engine != NullEngine.INSTANCE) {
            settings.setListener(() -> {
                if (Looper.myLooper() == owner.getWebViewLooper()) send(WebEngine::settingsChanged);
                else owner.post(() -> send(WebEngine::settingsChanged));
            });
            if (initialScale > 0) send(e -> e.zoomBy(initialScale / 100f));
            send(e -> e.resize(owner.getWidth(), owner.getHeight()));
        }
    }

    private <T> T call(Function<WebEngine, T> action, T fallback) {
        try {
            return action.apply(engine);
        } catch (RuntimeException | LinkageError failure) {
            WebEngineLoader.report("session", failure);
            closeEngine();
            return fallback;
        }
    }

    private void send(Consumer<WebEngine> action) {
        if (engine != NullEngine.INSTANCE) call(e -> { action.accept(e); return null; }, null);
    }

    private void closeEngine() {
        WebEngine old = engine;
        engine = NullEngine.INSTANCE;
        settings.setListener(null);
        try {
            old.destroy();
        } catch (RuntimeException | LinkageError failure) {
            WebEngineLoader.report("destroy", failure);
        }
        for (ScriptResult result : new ArrayList<>(pending)) result.onReceiveValue(null);
    }

    private void destroy() {
        if (destroyed) return;
        destroyed = true;
        closeEngine();
        interfaces.clear();
        messages.destroy();
        client = null;
        chrome = null;
        renderer = null;
        download = null;
        find = null;
        classifier = TextClassifier.NO_OP;
    }

    private final class ScriptResult implements ValueCallback<String> {
        private final ValueCallback<String> callback;

        ScriptResult(ValueCallback<String> callback) {
            this.callback = callback;
            pending.add(this);
        }

        @Override public void onReceiveValue(String value) {
            if (pending.remove(this)) callback.onReceiveValue(value);
        }
    }

    @SuppressWarnings("unchecked")
    private void navigate(String method, Object[] a) {
        if (destroyed) return;
        WebEngine.Request request;
        switch (method) {
            case "loadUrl":
                request = new WebEngine.Request(Kind.URL, (String) a[0],
                        a.length > 1 ? (Map<String, String>) a[1] : null, null, null, null, null, null);
                break;
            case "postUrl":
                request = new WebEngine.Request(Kind.POST, (String) a[0], null, (byte[]) a[1],
                        null, null, null, null);
                break;
            case "loadData":
                request = new WebEngine.Request(Kind.DATA, null, null, null,
                        (String) a[0], (String) a[1], (String) a[2], null);
                break;
            default:
                request = new WebEngine.Request(Kind.DATA_WITH_BASE_URL, (String) a[0], null, null,
                        (String) a[1], (String) a[2], (String) a[3], (String) a[4]);
        }
        open();
        if (!call(e -> e.load(request), false)) NullEngine.unavailable(owner, client, request);
    }

    private static final Object UNHANDLED = new Object();

    @Override public Object invoke(Object proxy, Method method, Object[] a) {
        Object result;
        try {
            result = dispatch(method, a);
        } catch (RuntimeException | Error failure) {
            TelemetryLog.invocation(TelemetryLog.Tier.ERROR, "webview", method);
            throw failure;
        }
        if (result == UNHANDLED) return fallback(proxy, method, a);
        TelemetryLog.invocation("saveWebArchive".equals(method.getName())
                ? TelemetryLog.Tier.NO_OP : TelemetryLog.Tier.HANDLED, "webview", method);
        return result;
    }

    @SuppressWarnings("unchecked")
    private Object dispatch(Method method, Object[] a) {
        String name = method.getName();
        switch (name) {
            case "init":
                if (a[0] != null) interfaces.putAll((Map<String, Object>) a[0]);
                privateBrowsing = (boolean) a[1];
                return null;
            case "getViewDelegate": return viewDelegate;
            case "getScrollDelegate": return scrollDelegate;
            case "getSettings": return settings;
            case "getWebViewClient": return client;
            case "getWebChromeClient": return chrome;
            case "getWebViewRenderProcessClient": return renderer;
            case "getContentWidth": return call(WebEngine::contentWidth, 0);
            case "getContentHeight": return call(WebEngine::contentHeight, 0);
            case "getTextClassifier": return classifier;
            case "getRendererRequestedPriority": return priority;
            case "getRendererPriorityWaivedWhenNotVisible": return waivePriority;
            case "isPaused": return paused;
            case "isPrivateBrowsingEnabled": return privateBrowsing;
            case "getScale": return call(WebEngine::scale, 1f);
            case "canZoomIn": return call(e -> e.canZoom(true), false);
            case "canZoomOut": return call(e -> e.canZoom(false), false);
            case "getProgress": return call(WebEngine::progress, 0);
            case "getUrl": return call(WebEngine::url, null);
            case "getOriginalUrl": return call(WebEngine::originalUrl, null);
            case "getTitle": return call(WebEngine::title, null);
            case "copyBackForwardList":
                WebBackForwardList history = call(WebEngine::history, null);
                return history == null ? new EmptyHistory() : history;
            case "getHitTestResult":
                WebView.HitTestResult hit = call(WebEngine::hitTest, null);
                if (hit != null) return hit;
                try { return WebView.HitTestResult.class.getConstructor().newInstance(); }
                catch (ReflectiveOperationException unavailable) { return null; }
            case "createWebMessageChannel": return HostMessagePort.pair();
            case "postMessageToMainFrame":
                messages.post(HostMessage.from((WebMessage) a[0]), (Uri) a[1]);
                return null;
            case "destroy": destroy(); return null;
            case "evaluateJavaScript":
                ValueCallback<String> callback = (ValueCallback<String>) a[1];
                open();
                ScriptResult result = callback == null ? null : new ScriptResult(callback);
                call(e -> { e.evaluateJavascript((String) a[0], result); return null; }, null);
                return null;
            case "saveWebArchive":
                if (a.length == 3 && a[2] != null) ((ValueCallback<String>) a[2]).onReceiveValue(null);
                return null;
            case "documentHasImages":
            case "requestFocusNodeHref":
            case "requestImageRef":
                Message response = (Message) a[0];
                if (response != null && !call(e -> e.requestNode(name, response), false)) {
                    response.arg1 = 0;
                    if (response.getTarget() != null) response.sendToTarget();
                }
                return null;
        }
        if (destroyed) return UNHANDLED;
        switch (name) {
            case "setWebViewClient":
                client = a[0] == null ? new WebViewClient() : (WebViewClient) a[0];
                send(WebEngine::settingsChanged);
                break;
            case "setWebChromeClient": chrome = (WebChromeClient) a[0]; send(WebEngine::settingsChanged); break;
            case "setWebViewRenderProcessClient": renderer = (WebViewRenderProcessClient) a[1]; break;
            case "setDownloadListener": download = (DownloadListener) a[0]; send(WebEngine::settingsChanged); break;
            case "setFindListener": find = (WebView.FindListener) a[0]; break;
            case "findAllAsync":
            case "findAll":
                WebView.FindListener callback = (ordinal, count, done) -> {
                    if (!destroyed && find != null) find.onFindResultReceived(ordinal, count, done);
                };
                if (engine == NullEngine.INSTANCE) callback.onFindResultReceived(0, 0, true);
                else send(e -> e.find((String) a[0], callback));
                if ("findAll".equals(name)) return 0;
                break;
            case "findNext": send(e -> e.findNext((boolean) a[0])); break;
            case "clearMatches": send(e -> e.find(null, null)); break;
            case "insertVisualStateCallback": {
                WebView.VisualStateCallback cb = (WebView.VisualStateCallback) a[1];
                Runnable complete = () -> { if (!destroyed) cb.onComplete((long) a[0]); };
                if (!call(e -> e.visualState(complete), false)) owner.post(complete);
                break;
            }
            case "pageUp":
            case "pageDown": return call(e -> e.page("pageDown".equals(name), (boolean) a[0]), false);
            case "setInitialScale":
                initialScale = (int) a[0];
                send(e -> e.zoomBy((initialScale > 0 ? initialScale / 100f : 1f) / e.scale()));
                break;
            case "zoomBy": return call(e -> e.zoomBy((float) a[0]), false);
            case "zoomIn": return call(e -> e.zoomBy(1.2f), false);
            case "zoomOut": return call(e -> e.zoomBy(1f / 1.2f), false);
            case "setRendererPriorityPolicy":
                priority = (int) a[0];
                waivePriority = (boolean) a[1];
                break;
            case "setTextClassifier":
                classifier = a[0] == null ? TextClassifier.NO_OP : (TextClassifier) a[0];
                break;
            case "setNetworkAvailable":
                online = (boolean) a[0];
                send(WebEngine::lifecycleChanged);
                break;
            case "onPause":
            case "onResume":
                paused = name.equals("onPause");
                send(WebEngine::lifecycleChanged);
                break;
            case "addJavascriptInterface":
                if (a[0] != null && a[1] != null) {
                    interfaces.put((String) a[1], a[0]);
                    send(WebEngine::interfacesChanged);
                }
                break;
            case "removeJavascriptInterface":
                if (interfaces.remove(a[0]) != null) send(WebEngine::interfacesChanged);
                break;
            case "loadUrl":
            case "postUrl":
            case "loadData":
            case "loadDataWithBaseURL": navigate(name, a); break;
            case "reload": send(WebEngine::reload); break;
            case "stopLoading": send(WebEngine::stopLoading); break;
            case "clearHistory": send(WebEngine::clearHistory); break;
            case "clearCache": send(e -> e.clearCache((boolean) a[0])); break;
            case "canGoBack": return call(e -> e.canGo(-1), false);
            case "canGoForward": return call(e -> e.canGo(1), false);
            case "canGoBackOrForward": return call(e -> e.canGo((int) a[0]), false);
            case "goBack": send(e -> e.go(-1)); break;
            case "goForward": send(e -> e.go(1)); break;
            case "goBackOrForward": send(e -> e.go((int) a[0])); break;
            case "setHttpAuthUsernamePassword":
                WebViewDatabase.getInstance(owner.getContext()).setHttpAuthUsernamePassword(
                        (String) a[0], (String) a[1], (String) a[2], (String) a[3]);
                break;
            case "getHttpAuthUsernamePassword":
                return WebViewDatabase.getInstance(owner.getContext()).getHttpAuthUsernamePassword(
                        (String) a[0], (String) a[1]);
            default: return UNHANDLED;
        }
        return null;
    }

    private Object scrollCall(Object proxy, Method method, Object[] args) {
        switch (method.getName()) {
            case "computeVerticalScrollOffset": return owner.getScrollY();
            case "computeHorizontalScrollOffset": return owner.getScrollX();
            case "computeVerticalScrollExtent": return owner.getHeight();
            case "computeVerticalScrollRange":
            case "computeHorizontalScrollRange":
                boolean vertical = method.getName().equals("computeVerticalScrollRange");
                int dimension = vertical ? call(WebEngine::contentHeight, 0) : call(WebEngine::contentWidth, 0);
                float density = owner.getResources().getDisplayMetrics().density;
                int range = Math.round(dimension * density * call(WebEngine::scale, 1f));
                return Math.max(range, vertical ? owner.getHeight() : owner.getWidth());
            default: return fallback(proxy, method, args);
        }
    }

    private Object viewCall(Object proxy, Method method, Object[] a) throws Throwable {
        switch (method.getName()) {
            case "setLayoutParams":
            case "setFrame":
            case "requestFocus":
            case "performLongClick":
            case "performAccessibilityAction":
            case "onHoverEvent":
            case "onGenericMotionEvent":
            case "onApplyWindowInsets":
            case "dispatchKeyEvent":
                if ("dispatchKeyEvent".equals(method.getName()) && call(e -> e.key((KeyEvent) a[0]), false)) {
                    return true;
                }
                if ("onGenericMotionEvent".equals(method.getName())
                        && ((MotionEvent) a[0]).getActionMasked() == MotionEvent.ACTION_SCROLL
                        && call(e -> e.touch((MotionEvent) a[0]), false)) {
                    return true;
                }
                // WebView delegates these methods instead of calling its superclass.
                try {
                    return access.getClass().getMethod("super_" + method.getName(), method.getParameterTypes())
                            .invoke(access, a);
                } catch (InvocationTargetException e) {
                    throw e.getCause();
                }
            case "setBackgroundColor": owner.setBackground(new ColorDrawable((int) a[0])); return null;
            case "onMeasure": {
                if (engine == NullEngine.INSTANCE) return null;
                int spec = (int) a[1];
                int mode = View.MeasureSpec.getMode(spec);
                int width = owner.getMeasuredWidth();
                if (width == 0 && View.MeasureSpec.getMode((int) a[0]) == View.MeasureSpec.AT_MOST) {
                    width = View.MeasureSpec.getSize((int) a[0]);
                }
                final int measuredWidth = width;
                int limit = mode == View.MeasureSpec.EXACTLY ? 0
                        : mode == View.MeasureSpec.AT_MOST ? View.MeasureSpec.getSize(spec)
                        : owner.getResources().getDisplayMetrics().heightPixels;
                int height = call(e -> e.measureHeight(measuredWidth, limit), -1);
                if (height >= 0 && limit > 0) {
                    height = Math.max(height, Math.max(owner.getMinimumHeight(), owner.getMeasuredHeight()));
                    access.getClass().getMethod("setMeasuredDimension", int.class, int.class)
                            .invoke(access, measuredWidth, View.resolveSize(height, spec));
                }
                return null;
            }
            case "onScrollChanged": send(e -> e.scrollChanged((int) a[0], (int) a[1])); return null;
            case "onSizeChanged": send(e -> e.resize((int) a[0], (int) a[1])); return null;
            case "onDraw": send(e -> e.draw((Canvas) a[0])); return null;
            case "onCheckIsTextEditor": return call(WebEngine::textEditor, false);
            case "onCreateInputConnection":
                return call(e -> e.inputConnection((EditorInfo) a[0]), null);
            case "onTouchEvent": return call(e -> e.touch((MotionEvent) a[0]), false);
            default: return fallback(proxy, method, a);
        }
    }

    private static Object fallback(Object proxy, Method method, Object[] args) {
        if (method.getDeclaringClass() == Object.class) {
            switch (method.getName()) {
                case "equals": return proxy == args[0];
                case "hashCode": return System.identityHashCode(proxy);
                case "toString": return "ArtletWebViewProvider";
            }
        }
        TelemetryLog.invocation(TelemetryLog.Tier.STUB_DEFAULT, "webview", method);
        Class<?> type = method.getReturnType();
        if (type == boolean.class) return false;
        if (type == int.class) return 0;
        if (type == long.class) return 0L;
        if (type == float.class) return 0f;
        return null;
    }

    private static final class EmptyHistory extends WebBackForwardList {
        @Override public WebHistoryItem getCurrentItem() { return null; }
        @Override public int getCurrentIndex() { return -1; }
        @Override public WebHistoryItem getItemAtIndex(int index) { return null; }
        @Override public int getSize() { return 0; }
        @Override protected WebBackForwardList clone() { return new EmptyHistory(); }
    }
}
