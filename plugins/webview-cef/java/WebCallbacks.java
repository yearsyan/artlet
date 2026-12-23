package dev.artlet.cef;

import android.net.Uri;
import android.webkit.WebResourceError;
import android.webkit.WebResourceRequest;
import android.webkit.WebResourceResponse;
import android.webkit.WebView;
import android.webkit.WebViewClient;

import org.json.JSONException;
import org.json.JSONObject;

import java.util.Collections;
import java.util.Iterator;
import java.util.Map;
import java.util.TreeMap;

/** Convert CEF events on the WebView looper. The platform's request overloads
 * forward to legacy WebViewClient methods where appropriate. */
final class WebCallbacks implements WebResourceRequest {
    private static final boolean DIAG = "1".equals(System.getenv("ARTLET_WEBVIEW_DIAGNOSTICS"));
    private final Uri url;
    private final String method;
    private final boolean main, gesture, redirect;
    private final Map<String, String> headers;

    WebCallbacks(JSONObject details) {
        url = Uri.parse(details.optString("url", ""));
        main = details.optBoolean("main", true);
        gesture = details.optBoolean("gesture");
        redirect = details.optBoolean("redirect");
        method = details.optString("method", "GET");
        headers = headers(details.optJSONObject("headers"));
    }

    private static Map<String, String> headers(JSONObject values) {
        if (values == null) return Collections.emptyMap();
        Map<String, String> result = new TreeMap<>(String.CASE_INSENSITIVE_ORDER);
        for (Iterator<String> it = values.keys(); it.hasNext();) {
            String name = it.next();
            result.put(name, values.optString(name));
        }
        return Collections.unmodifiableMap(result);
    }

    @Override public Uri getUrl() { return url; }
    @Override public boolean isForMainFrame() { return main; }
    @Override public boolean hasGesture() { return gesture; }
    @Override public boolean isRedirect() { return redirect; }
    @Override public String getMethod() { return method; }
    @Override public Map<String, String> getRequestHeaders() { return headers; }

    static void dispatch(WebView view, Channel channel, boolean navigation, String packet) {
        JSONObject details;
        try {
            details = new JSONObject(packet);
        } catch (JSONException invalid) {
            return;
        }
        WebCallbacks request = new WebCallbacks(details);
        WebViewClient client = view.getWebViewClient();
        if (navigation) {
            int id = details.optInt("id");
            boolean handled = true;
            try {
                handled = client.shouldOverrideUrlLoading(view, request);
            } finally {
                if (id != 0) channel.post('q', id, handled ? 1 : 0);
            }
            boolean external = details.has("internal")
                    ? !details.optBoolean("internal") : !request.internal();
            if (DIAG) System.err.println("[Artlet][CEF] navigation "
                    + (external ? "custom" : "internal") + (handled ? " handled" : " declined"));
            if (external && !handled) {
                request.fail(view, WebViewClient.ERROR_UNSUPPORTED_SCHEME, "Unsupported URL scheme");
            }
        } else if (details.has("status")) {
            int status = details.optInt("status");
            String reason = details.optString("reason");
            if (reason.trim().isEmpty() || !reason.matches("[ -~]+")) reason = "HTTP " + status;
            if (DIAG) System.err.println("[Artlet][CEF] HTTP "
                    + (request.main ? "main " : "resource ") + status);
            WebResourceResponse response = new WebResourceResponse(details.optString("mime"),
                    details.optString("charset"), status, reason,
                    headers(details.optJSONObject("responseHeaders")), null);
            client.onReceivedHttpError(view, request, response);
        } else {
            int code = details.optInt("error");
            if (DIAG) System.err.println("[Artlet][CEF] network "
                    + (request.main ? "main " : "resource ") + code);
            request.fail(view, androidError(code), "Chromium network error " + code);
        }
    }

    private boolean internal() {
        String scheme = url.getScheme();
        return "http".equals(scheme) || "https".equals(scheme) || "data".equals(scheme)
                || "about:blank".equals(url.toString()) || url.toString().startsWith("file:///android_asset/");
    }

    static void failed(WebView view, String url, int code, String description) {
        JSONObject details = new JSONObject();
        try {
            details.put("url", url);
        } catch (JSONException impossible) {
            throw new AssertionError(impossible);
        }
        new WebCallbacks(details).fail(view, code, description);
    }

    private void fail(WebView view, int code, String description) {
        view.getWebViewClient().onReceivedError(view, this, new WebResourceError() {
            @Override public int getErrorCode() { return code; }
            @Override public CharSequence getDescription() { return description; }
        });
    }

    // net/base/net_error_list.h. Certificate errors remain failures, never retried.
    private static int androidError(int net) {
        if (net <= -200 && net > -300) return WebViewClient.ERROR_FAILED_SSL_HANDSHAKE;
        switch (net) {
            case -6: return WebViewClient.ERROR_FILE_NOT_FOUND;
            case -7: case -118: return WebViewClient.ERROR_TIMEOUT;
            case -100: case -101: case -102: case -103: case -104: case -106: case -109:
                return WebViewClient.ERROR_CONNECT;
            case -105: case -137: return WebViewClient.ERROR_HOST_LOOKUP;
            case -107: case -113: return WebViewClient.ERROR_FAILED_SSL_HANDSHAKE;
            case -300: return WebViewClient.ERROR_BAD_URL;
            case -301: case -302: return WebViewClient.ERROR_UNSUPPORTED_SCHEME;
            case -310: return WebViewClient.ERROR_REDIRECT_LOOP;
            case -324: case -330: return WebViewClient.ERROR_IO;
            default: return WebViewClient.ERROR_UNKNOWN;
        }
    }
}
