package dev.artlet.services;

import android.webkit.GeolocationPermissions;
import dev.artlet.webview.WebEngine;
import dev.artlet.webview.WebEngineLoader;
import android.webkit.ServiceWorkerClient;
import android.webkit.ServiceWorkerController;
import android.webkit.ServiceWorkerWebSettings;
import android.webkit.TracingConfig;
import android.webkit.TracingController;
import android.webkit.ValueCallback;
import android.webkit.WebSettings;
import android.webkit.WebStorage;
import android.webkit.WebViewDatabase;

import java.io.OutputStream;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.Executor;

/** WebKit singletons are available even in an APK that never creates a WebView. */
@SuppressWarnings("deprecation")
final class WebViewServices {
    private final WebStorage storage;

    WebViewServices(WebEngineLoader loader) {
        storage = new WebStorage() {
            @Override public void getOrigins(ValueCallback<Map> callback) {
                if (callback == null) return;
                WebEngine.SiteStorage backend = loader.storage();
                if (backend == null) {
                    callback.onReceiveValue(Collections.emptyMap());
                    return;
                }
                backend.query(null, sites -> {
                    Map<String, Origin> result = new HashMap<>();
                    for (Map.Entry<String, WebEngine.Site> entry : sites.entrySet()) {
                        WebEngine.Site site = entry.getValue();
                        result.put(entry.getKey(), new StoredOrigin(entry.getKey(), site));
                    }
                    callback.onReceiveValue(result);
                });
            }

            private void bytes(String origin, boolean quota, ValueCallback<Long> callback) {
                if (callback == null) return;
                WebEngine.SiteStorage backend = loader.storage();
                if (backend == null || origin == null || origin.isEmpty()) {
                    callback.onReceiveValue(0L);
                    return;
                }
                backend.query(origin, sites -> {
                    // The backend canonicalizes the URL (e.g. default port or trailing slash).
                    WebEngine.Site site = sites.size() == 1 ? sites.values().iterator().next() : null;
                    callback.onReceiveValue(site == null ? 0L : quota ? site.quota : site.usage);
                });
            }

            @Override public void getUsageForOrigin(String origin, ValueCallback<Long> callback) {
                bytes(origin, false, callback);
            }

            @Override public void getQuotaForOrigin(String origin, ValueCallback<Long> callback) {
                bytes(origin, true, callback);
            }

            @Override public void deleteOrigin(String origin) {
                if (origin == null || origin.isEmpty()) return;
                WebEngine.SiteStorage backend = loader.storage();
                if (backend != null) backend.clear(origin);
            }

            @Override public void deleteAllData() {
                WebEngine.SiteStorage backend = loader.storage();
                if (backend != null) backend.clear(null);
            }
        };
    }

    private static final class StoredOrigin extends WebStorage.Origin {
        StoredOrigin(String name, WebEngine.Site site) { super(name, site.quota, site.usage); }
    }

    private final GeolocationPermissions locations = new GeolocationPermissions() {
        private final Set<String> origins = ConcurrentHashMap.newKeySet();
        @Override public void getOrigins(ValueCallback<Set<String>> callback) {
            if (callback != null) callback.onReceiveValue(new HashSet<>(origins));
        }
        @Override public void getAllowed(String origin, ValueCallback<Boolean> callback) {
            if (callback != null) callback.onReceiveValue(origin != null && origins.contains(origin));
        }
        @Override public void allow(String origin) { if (origin != null) origins.add(origin); }
        @Override public void clear(String origin) { if (origin != null) origins.remove(origin); }
        @Override public void clearAll() { origins.clear(); }
    };

    private final WebViewDatabase database = new WebViewDatabase() {
        private final Map<String, Map<String, String[]>> auth = new ConcurrentHashMap<>();

        @Override public void setHttpAuthUsernamePassword(String host, String realm,
                                                          String username, String password) {
            if (host == null || realm == null) return;
            auth.computeIfAbsent(host, h -> new ConcurrentHashMap<>())
                    .put(realm, new String[]{username, password});
        }
        @Override public String[] getHttpAuthUsernamePassword(String host, String realm) {
            if (host == null || realm == null) return null;
            String[] pair = auth.getOrDefault(host, Collections.emptyMap()).get(realm);
            return pair == null ? null : pair.clone();
        }
        @Override public boolean hasHttpAuthUsernamePassword() { return !auth.isEmpty(); }
        @Override public void clearHttpAuthUsernamePassword() { auth.clear(); }
        @Override public boolean hasUsernamePassword() { return false; }
        @Override public void clearUsernamePassword() {}
        @Override public boolean hasFormData() { return false; }
        @Override public void clearFormData() {}
    };

    private final ServiceWorkerController workers = new ServiceWorkerController() {
        private final ServiceWorkerWebSettings settings = new ServiceWorkerWebSettings() {
            private int cache = WebSettings.LOAD_DEFAULT;
            private boolean content = true;
            private boolean files;
            private boolean block;
            @Override public void setCacheMode(int mode) { cache = mode; }
            @Override public int getCacheMode() { return cache; }
            @Override public void setAllowContentAccess(boolean allow) { content = allow; }
            @Override public boolean getAllowContentAccess() { return content; }
            @Override public void setAllowFileAccess(boolean allow) { files = allow; }
            @Override public boolean getAllowFileAccess() { return files; }
            @Override public void setBlockNetworkLoads(boolean flag) { block = flag; }
            @Override public boolean getBlockNetworkLoads() { return block; }
        };
        @Override public ServiceWorkerWebSettings getServiceWorkerWebSettings() { return settings; }
        @Override public void setServiceWorkerClient(ServiceWorkerClient client) {}
    };

    private final TracingController tracing = new TracingController() {
        @Override public boolean isTracing() { return false; }
        @Override public void start(TracingConfig config) {}
        @Override public boolean stop(OutputStream output, Executor executor) { return false; }
    };

    Object get(String name) {
        switch (name) {
            case "getWebStorage": return storage;
            case "getWebViewDatabase": return database;
            case "getGeolocationPermissions": return locations;
            case "getServiceWorkerController": return workers;
            case "getTracingController": return tracing;
            default: return null;
        }
    }
}
