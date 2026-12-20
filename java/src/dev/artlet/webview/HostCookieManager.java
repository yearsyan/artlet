package dev.artlet.webview;

import android.net.Uri;
import android.os.Handler;
import android.os.Looper;
import android.webkit.CookieManager;
import android.webkit.ValueCallback;
import android.webkit.WebView;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.security.GeneralSecurityException;
import java.text.ParseException;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.Locale;
import java.util.Map;
import java.util.Objects;
import java.util.Set;
import java.util.WeakHashMap;
import java.util.concurrent.Executor;
import java.util.concurrent.Executors;

import dev.artlet.security.AppSecrets;
import dev.artlet.webview.WebEngine.Cookie;

/** Process-local jar. Browser sessions exchange records, never document.cookie strings. */
@SuppressWarnings("deprecation")
public final class HostCookieManager extends CookieManager implements WebEngine.CookieStore {
    private final Map<String, Cookie> entries = new LinkedHashMap<>();
    private final Set<Runnable> observers = Collections.newSetFromMap(new WeakHashMap<>());
    private boolean accept = true;
    private long generation;
    private boolean dirty, queued, storageUnavailable;
    private static volatile HostCookieManager active;
    private static final Executor writer = Executors.newSingleThreadExecutor(task -> {
        Thread thread = new Thread(task, "Artlet-CookieWriter");
        thread.setDaemon(true);
        return thread;
    });

    public HostCookieManager() {
        AppSecrets storage = AppSecrets.get();
        if (storage != null) {
            try {
                byte[] raw = storage.read(AppSecrets.Store.COOKIES);
                if (raw != null) {
                    DataInputStream data = new DataInputStream(new ByteArrayInputStream(raw));
                    while (data.available() > 0) {
                        Cookie c = new Cookie(data.readUTF(), data.readUTF(), data.readUTF(), data.readUTF(),
                                data.readBoolean(), data.readBoolean(), data.readInt(), data.readLong());
                        if (c.expires > System.currentTimeMillis()) entries.put(c.key(), c);
                    }
                }
            } catch (IOException | GeneralSecurityException | RuntimeException error) {
                entries.clear();
                storageUnavailable = true;
                reportStorageFailure("read", error);
            }
        }
        active = this;
    }

    public static void flushIfActive() {
        HostCookieManager jar = active;
        if (jar != null) jar.flush();
    }

    private static void reportStorageFailure(String task, Exception error) {
        System.err.println("[Artlet][Cookies] " + task + " failed (" +
                error.getClass().getSimpleName() + ")");
    }

    @Override public synchronized long clearGeneration() { return generation; }

    @Override public synchronized void observe(Runnable observer) { observers.add(observer); }
    @Override public synchronized void unsubscribe(Runnable observer) { observers.remove(observer); }
    private void changed() {
        if (!storageUnavailable && AppSecrets.get() != null) {
            dirty = true;
            if (!queued) {
                queued = true;
                writer.execute(() -> {
                    synchronized (HostCookieManager.this) {
                        queued = false;
                        flush();
                    }
                });
            }
        }
        // Observers schedule work on the owning view's Looper.
        for (Runnable observer : new ArrayList<>(observers)) observer.run();
    }

    @Override public synchronized Map<String, Cookie> snapshot() {
        prune();
        return new LinkedHashMap<>(entries);
    }

    @Override public synchronized void merge(long expected, Map<String, Cookie> before,
                                             Map<String, Cookie> after) {
        if (!accept || generation != expected) return;
        boolean modified = false;
        Set<String> keys = new HashSet<>(before.keySet());
        keys.addAll(after.keySet());
        for (String key : keys) {
            Cookie old = before.get(key), next = after.get(key);
            // A stale visitor must not undo logout or a write from another WebView.
            if (Objects.equals(old, next) || !Objects.equals(entries.get(key), old)) continue;
            if (next == null) entries.remove(key);
            else entries.put(key, next);
            modified = true;
        }
        if (modified) changed();
    }

    @Override public synchronized void setAcceptCookie(boolean enabled) {
        if (accept == enabled) return;
        accept = enabled;
        changed();
    }
    @Override public synchronized boolean acceptCookie() { return accept; }
    @Override public void setAcceptThirdPartyCookies(WebView view, boolean enabled) {
        ((HostWebSettings) view.getSettings()).setAcceptThirdPartyCookies(enabled);
    }
    @Override public boolean acceptThirdPartyCookies(WebView view) {
        return ((HostWebSettings) view.getSettings()).getAcceptThirdPartyCookies();
    }

    private static Uri parse(String url) {
        if (url == null || url.isEmpty()) return null;
        Uri uri = Uri.parse(url.contains("://") ? url : "https://" + url);
        if (!"http".equalsIgnoreCase(uri.getScheme()) && !"https".equalsIgnoreCase(uri.getScheme()))
            return null;
        return uri.getHost() == null || uri.getHost().isEmpty() ? null : uri;
    }

    private static long date(String value) {
        for (String pattern : new String[]{"EEE, dd MMM yyyy HH:mm:ss zzz",
                "EEE, dd-MMM-yyyy HH:mm:ss zzz", "EEE, dd-MMM-yy HH:mm:ss zzz"}) {
            try {
                return Math.max(1, new SimpleDateFormat(pattern, Locale.US).parse(value).getTime());
            } catch (ParseException ignored) {}
        }
        return 0;
    }

    @Override public void setCookie(String url, String value) { put(url, value); }
    @Override public void setCookie(String url, String value, ValueCallback<Boolean> callback) {
        Handler target = callbackHandler(callback);
        boolean ok = put(url, value);
        if (target != null) target.post(() -> callback.onReceiveValue(ok));
    }

    private static Handler callbackHandler(ValueCallback<Boolean> callback) {
        if (callback == null) return null;
        Looper looper = Looper.myLooper();
        if (looper == null) throw new IllegalStateException("Cookie callback requires a Looper");
        return new Handler(looper);
    }

    private synchronized boolean put(String url, String line) {
        Uri uri = parse(url);
        if (!accept || uri == null || line == null || line.length() > 4096
                || line.indexOf('\r') >= 0 || line.indexOf('\n') >= 0 || line.indexOf('\0') >= 0)
            return false;
        String[] parts = line.split(";", -1);
        int eq = parts[0].indexOf('=');
        if (eq <= 0) return false;
        String name = parts[0].substring(0, eq).trim(), value = parts[0].substring(eq + 1).trim();
        if (!name.matches("[!#$%&'*+.^_`|~0-9a-zA-Z-]+")) return false;
        String host = uri.getHost().toLowerCase(Locale.ROOT);
        boolean https = "https".equalsIgnoreCase(uri.getScheme());
        String domain = host, path = uri.getEncodedPath();
        int slash = path == null ? -1 : path.lastIndexOf('/');
        path = slash <= 0 ? "/" : path.substring(0, slash);
        boolean secure = false, httpOnly = false;
        long now = System.currentTimeMillis(), expires = 0, maxAge = 0;
        int sameSite = 0;
        for (int i = 1; i < parts.length; ++i) {
            String[] attr = parts[i].trim().split("=", 2);
            String v = attr.length == 2 ? attr[1].trim() : "";
            switch (attr[0].trim().toLowerCase(Locale.ROOT)) {
                case "path": if (v.startsWith("/")) path = v; break;
                case "domain":
                    v = v.toLowerCase(Locale.ROOT);
                    if (v.startsWith(".")) v = v.substring(1);
                    // Without Chromium's public-suffix list, never widen an app write
                    // to a parent. Domain cookies received from CEF are already vetted.
                    if (!host.equals(v)) return false;
                    if (host.contains(".") && !host.matches("[0-9.]+")) domain = "." + host;
                    break;
                case "httponly": httpOnly = true; break;
                case "secure": secure = true; break;
                case "samesite":
                    if ("strict".equalsIgnoreCase(v)) sameSite = 3;
                    if ("lax".equalsIgnoreCase(v)) sameSite = 2;
                    if ("none".equalsIgnoreCase(v)) sameSite = 1;
                    break;
                case "expires": expires = date(v); break;
                case "max-age":
                    try {
                        long seconds = Long.parseLong(v);
                        maxAge = seconds <= 0 ? now : now + Math.min(seconds, 34560000L) * 1000;
                    } catch (NumberFormatException ignored) {}
                    break;
            }
        }
        if ((secure && !https) || (sameSite == 1 && !secure)
                || (name.startsWith("__Secure-") && !secure)
                || (name.startsWith("__Host-") && (!secure || !domain.equals(host) || !path.equals("/"))))
            return false;
        if (maxAge != 0) expires = maxAge;
        Cookie cookie = new Cookie(domain, path, name, value, secure, httpOnly, sameSite, expires);
        String key = cookie.key();
        Cookie old = entries.get(key);
        if (old != null && old.secure && !https) return false;
        if (expires != 0 && expires <= now) entries.remove(key);
        else entries.put(key, cookie);
        changed();
        return true;
    }

    @Override public synchronized String getCookie(String url) {
        Uri uri = parse(url);
        if (uri == null) return null;
        String host = uri.getHost().toLowerCase(Locale.ROOT);
        String path = uri.getEncodedPath();
        if (path == null || path.isEmpty()) path = "/";
        boolean https = "https".equalsIgnoreCase(uri.getScheme());
        prune();
        ArrayList<Cookie> matches = new ArrayList<>();
        for (Cookie c : entries.values()) {
            if (c.secure && !https) continue;
            if (!(host.equals(c.domain) || (c.domain.startsWith(".")
                    && (host.equals(c.domain.substring(1)) || host.endsWith(c.domain))))) continue;
            if (!path.equals(c.path) && !path.startsWith(c.path.endsWith("/") ? c.path : c.path + "/"))
                continue;
            matches.add(c);
        }
        matches.sort(Comparator.comparingInt((Cookie c) -> c.path.length()).reversed());
        StringBuilder result = new StringBuilder();
        for (Cookie c : matches) {
            if (result.length() > 0) result.append("; ");
            result.append(c.name).append('=').append(c.value);
        }
        return result.length() == 0 ? null : result.toString();
    }

    private void prune() {
        long now = System.currentTimeMillis();
        entries.values().removeIf(c -> c.expires != 0 && c.expires <= now);
    }

    private synchronized boolean clear(boolean sessionOnly) {
        prune();
        if (!sessionOnly) {
            ++generation;
            storageUnavailable = false;
        }
        boolean had = entries.values().removeIf(c -> !sessionOnly || c.expires == 0);
        changed();
        return had;
    }

    @Override public void removeSessionCookie() { clear(true); }
    @Override public void removeSessionCookies(ValueCallback<Boolean> cb) {
        Handler target = callbackHandler(cb);
        boolean had = clear(true);
        if (target != null) target.post(() -> cb.onReceiveValue(had));
    }
    @Override public void removeAllCookie() { clear(false); }
    @Override public void removeAllCookies(ValueCallback<Boolean> cb) {
        Handler target = callbackHandler(cb);
        boolean had = clear(false);
        if (target != null) target.post(() -> cb.onReceiveValue(had));
    }
    @Override public synchronized boolean hasCookies() { prune(); return !entries.isEmpty(); }
    @Override public synchronized void removeExpiredCookie() { prune(); changed(); }
    @Override public synchronized void flush() {
        if (!dirty || storageUnavailable) return;
        try {
            ByteArrayOutputStream buffer = new ByteArrayOutputStream();
            DataOutputStream data = new DataOutputStream(buffer);
            long now = System.currentTimeMillis();
            for (Cookie c : entries.values()) {
                if (c.expires <= now) continue;  // Includes session cookies.
                data.writeUTF(c.domain);
                data.writeUTF(c.path);
                data.writeUTF(c.name);
                data.writeUTF(c.value);
                data.writeBoolean(c.secure);
                data.writeBoolean(c.httpOnly);
                data.writeInt(c.sameSite);
                data.writeLong(c.expires);
            }
            AppSecrets.get().write(AppSecrets.Store.COOKIES,
                    buffer.size() == 0 ? null : buffer.toByteArray());
            dirty = false;
        } catch (IOException | GeneralSecurityException | RuntimeException failure) {
            reportStorageFailure("write", failure);
        }
    }

    // API 37 hidden methods not in the SDK jar.
    public String getCookie(String url, boolean privateBrowsing) {
        return privateBrowsing ? null : getCookie(url);
    }
    public boolean hasCookies(boolean privateBrowsing) { return !privateBrowsing && hasCookies(); }
    protected boolean allowFileSchemeCookiesImpl() { return false; }
    protected void setAcceptFileSchemeCookiesImpl(boolean accept) {}
}
