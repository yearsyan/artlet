package dev.artlet.cef;

import android.webkit.WebResourceRequest;
import android.webkit.WebResourceResponse;
import android.webkit.WebSettings;
import android.webkit.WebView;
import android.webkit.WebViewClient;

import dev.artlet.webview.WebEngine;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.util.Map;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.RejectedExecutionException;
import java.util.concurrent.ThreadPoolExecutor;
import java.util.concurrent.TimeUnit;

/** Only WebViewClient's interception callback and stream reads run off the view thread. */
final class WebResources {
    // Keep these bits in sync with resources::Option.
    private static final int INTERCEPT = 1, NOTIFY_LOAD = 2, BLOCK_IMAGES = 4,
            NO_CACHE = 8, CACHE_ONLY = 16, CHROME_CLIENT = 32, DOWNLOAD = 64,
            ALLOW_FILE_FROM_FILE = 128;
    private static final int REQUEST_LIMIT = 8 * 1024 * 1024;
    private static final int RESPONSE_LIMIT = 8 * 1024 * 1024;
    private static final long RESPONSE_QUEUE_WAIT_MS = 2000;
    private final ThreadPoolExecutor workers = new ThreadPoolExecutor(4, 4, 15, TimeUnit.SECONDS,
            new ArrayBlockingQueue<>(64), job -> {
                Thread thread = new Thread(job, "ArtletWeb-resources");
                thread.setDaemon(true);
                return thread;
            });

    WebResources() {
        workers.allowCoreThreadTimeOut(true);
    }

    private static boolean overrides(WebViewClient client, String name, Class<?> arg) {
        try {
            return client.getClass().getMethod(name, WebView.class, arg).getDeclaringClass()
                    != WebViewClient.class;
        } catch (ReflectiveOperationException ignored) {
            return false;
        }
    }

    static boolean intercepts(WebView view) {
        WebViewClient client = view.getWebViewClient();
        return client != null
                && (overrides(client, "shouldInterceptRequest", WebResourceRequest.class)
                        || overrides(client, "shouldInterceptRequest", String.class));
    }

    static int options(WebView view, boolean downloads) {
        WebViewClient client = view.getWebViewClient();
        WebSettings settings = view.getSettings();
        int flags = 0;
        if (intercepts(view)) flags |= INTERCEPT;
        if (overrides(client, "onLoadResource", String.class)) flags |= NOTIFY_LOAD;
        if (!settings.getLoadsImagesAutomatically() || settings.getBlockNetworkImage()) flags |= BLOCK_IMAGES;
        if (settings.getCacheMode() == WebSettings.LOAD_NO_CACHE) flags |= NO_CACHE;
        if (settings.getCacheMode() == WebSettings.LOAD_CACHE_ONLY) flags |= CACHE_ONLY;
        if (view.getWebChromeClient() != null) flags |= CHROME_CLIENT;
        if (downloads) flags |= DOWNLOAD;
        if (settings.getAllowFileAccessFromFileURLs() || settings.getAllowUniversalAccessFromFileURLs()) {
            flags |= ALLOW_FILE_FROM_FILE;
        }
        return flags;
    }

    static boolean hasHeaders(Map<String, String> entries) {
        if (entries == null || entries.isEmpty()) return false;
        for (Map.Entry<String, String> e : entries.entrySet()) {
            if (e.getKey() != null && e.getValue() != null) return true;
        }
        return false;
    }

    private static JSONObject headers(Map<String, String> entries) throws JSONException {
        JSONObject result = new JSONObject();
        if (entries == null) return result;
        int size = 0;
        for (Map.Entry<String, String> e : entries.entrySet()) {
            String name = e.getKey(), value = e.getValue();
            // Android WebView ignores null header keys/values (e.g. {"Referer": null})
            // instead of aborting the load or response.
            if (name == null || value == null) continue;
            if (!name.matches("[!#$%&'*+.^_\\x60|~0-9A-Za-z-]+")
                    || value.indexOf('\n') >= 0 || value.indexOf('\r') >= 0 || value.indexOf('\0') >= 0)
                throw new IllegalArgumentException("Invalid HTTP header");
            if (name.equalsIgnoreCase("Host") || name.equalsIgnoreCase("Connection")
                    || name.equalsIgnoreCase("Transfer-Encoding") || name.equalsIgnoreCase("Content-Length"))
                continue;
            size += name.length() + value.length();
            if (size > 65536) throw new IllegalArgumentException("Headers too large");
            result.put(name.equalsIgnoreCase("Referer") ? "Referer" : name, value);
        }
        return result;
    }

    static void load(Channel channel, WebEngine.Request request) {
        try {
            if (request.body != null && request.body.length > REQUEST_LIMIT)
                throw new IllegalArgumentException("Request too large");
            JSONObject data = new JSONObject().put("url", request.url)
                    .put("post", request.kind == WebEngine.Kind.POST).put("headers", headers(request.headers));
            channel.binary('P', data.toString(), request.body);
        } catch (JSONException error) {
            throw new IllegalArgumentException("Invalid request");
        }
    }

    void request(WebView view, Channel channel, String message) {
        JSONObject data;
        try {
            data = new JSONObject(message);
        } catch (JSONException invalid) {
            return;
        }
        int id = data.optInt("id");
        WebCallbacks request = new WebCallbacks(data);
        WebViewClient client = view.getWebViewClient();
        if (id == 0) {
            client.onLoadResource(view, request.getUrl().toString());
            return;
        }
        try {
            workers.execute(() -> {
                try {
                    WebResourceResponse result = client.shouldInterceptRequest(view, request);
                    if (result == null) {
                        channel.post('r', id);
                        channel.onUi(() -> client.onLoadResource(view, request.getUrl().toString()));
                        return;
                    }
                    respond(channel, id, result);
                } catch (IOException | JSONException | RuntimeException failure) {
                    // Don't issue a network request if a supplied stream failed.
                    channel.tryBinary('r', "{\"status\":500,\"reason\":\"Interception failed\"}",
                            null, RESPONSE_QUEUE_WAIT_MS, id);
                }
            });
        } catch (RejectedExecutionException full) {
            channel.tryBinary('r', "{\"status\":503,\"reason\":\"Busy\"}", null, 0, id);
        }
    }

    private static void respond(Channel channel, int id, WebResourceResponse response)
            throws IOException, JSONException {
        try (InputStream input = response.getData()) {
            int status = response.getStatusCode();
            if (status == 0) status = input == null ? 404 : 200;
            String reason = response.getReasonPhrase();
            if (reason == null || reason.isEmpty()) reason = status == 200 ? "OK" : "Not Found";
            String mime = response.getMimeType();
            String encoding = response.getEncoding();
            if (mime != null) {
                int semi = mime.indexOf(';');
                if (semi >= 0) {
                    if (encoding == null || encoding.isEmpty()) {
                        String params = mime.substring(semi + 1);
                        int cs = params.toLowerCase(java.util.Locale.ROOT).indexOf("charset=");
                        if (cs >= 0) {
                            String val = params.substring(cs + 8).trim();
                            int end = val.indexOf(';');
                            encoding = (end >= 0 ? val.substring(0, end) : val).trim();
                        }
                    }
                    mime = mime.substring(0, semi).trim();
                }
            }
            JSONObject meta = new JSONObject().put("status", status).put("reason", reason)
                    .put("type", mime).put("encoding", encoding)
                    .put("headers", headers(response.getResponseHeaders()));
            ByteArrayOutputStream body = new ByteArrayOutputStream();
            if (input != null) {
                byte[] buffer = new byte[16384];
                int length;
                int emptyReads = 0;
                while ((length = input.read(buffer)) != -1) {
                    if (length == 0) {
                        if (++emptyReads > 8) throw new IOException("Empty stream read");
                        continue;
                    }
                    emptyReads = 0;
                    if (length > RESPONSE_LIMIT - body.size()) throw new IOException("Stream limit");
                    body.write(buffer, 0, length);
                }
            }
            if (!channel.tryBinary('r', meta.toString(), body.toByteArray(), RESPONSE_QUEUE_WAIT_MS, id)) {
                channel.tryBinary('r', "{\"status\":503,\"reason\":\"Busy\"}", null, 0, id);
            }
        }
    }

    void close() { workers.shutdownNow(); }
}
