package dev.artlet.webview;

import android.net.Uri;
import android.webkit.ValueCallback;
import android.webkit.WebResourceError;
import android.webkit.WebResourceRequest;
import android.webkit.WebView;
import android.webkit.WebViewClient;

import java.util.Collections;
import java.util.Map;

import dev.artlet.services.TelemetryLog;

/** No browser, network access or script execution. No retained per-view state. */
enum NullEngine implements WebEngine {
    INSTANCE;

    @Override public boolean load(Request request) { return false; }
    @Override public void evaluateJavascript(String script, ValueCallback<String> result) {
        if (result != null) result.onReceiveValue(null);
    }
    @Override public void destroy() {}

    private static Uri origin(Request request) {
        if (request.kind == Kind.DATA) return Uri.parse("data:");
        if (request.url != null) {
            Uri uri = Uri.parse(request.url);
            String scheme = uri.getScheme();
            if (("https".equalsIgnoreCase(scheme) || "http".equalsIgnoreCase(scheme))
                    && uri.getHost() != null) {
                return new Uri.Builder().scheme(scheme).authority(uri.getHost()).build();
            }
        }
        return Uri.EMPTY;
    }

    static void unavailable(WebView owner, WebViewClient client, Request request) {
        final Uri safe = origin(request);
        final boolean post = request.kind == Kind.POST;
        TelemetryLog.record(TelemetryLog.Tier.STUB_DEFAULT, "WebViewProvider." + request.kind,
                "no_engine");
        if (client == null) return;
        WebResourceRequest info = new WebResourceRequest() {
            @Override public Uri getUrl() { return safe; }
            @Override public boolean isForMainFrame() { return true; }
            @Override public boolean isRedirect() { return false; }
            @Override public boolean hasGesture() { return false; }
            @Override public String getMethod() { return post ? "POST" : "GET"; }
            @Override public Map<String, String> getRequestHeaders() { return Collections.emptyMap(); }
        };
        WebResourceError error = new WebResourceError() {
            @Override public int getErrorCode() { return WebViewClient.ERROR_UNSUPPORTED_SCHEME; }
            @Override public CharSequence getDescription() {
                return "WebView rendering engine unavailable";
            }
        };
        // The framework implementation forwards main-frame errors to the legacy overload.
        client.onReceivedError(owner, info, error);
    }
}
