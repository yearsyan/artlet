package dev.artlet.services;

import java.io.File;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.Collections;
import java.util.EnumMap;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.atomic.AtomicInteger;

/** One bounded, process-local session per APK. Never retain arguments, results or Throwables. */
public final class TelemetryLog {
    public enum Tier {
        HANDLED, PARTIAL, NO_OP, STUB_DEFAULT, MISSING_SERVICE, MISSING_FILE, UNSUPPORTED, ERROR, DENIED
    }

    static final int MAX_ENTRIES = 2048;
    private static volatile Session current;

    private TelemetryLog() {}

    static native String[] nativeSnapshot();

    // The native resolver supplies a fixed-vocabulary key, never the original path.
    static void missingFile(String key) {
        Session s = current;
        if (s != null) s.hit(Tier.MISSING_FILE, "file", key, null);
    }

    public static void begin() {
        String mode = System.getProperty("artlet.compat", "trace");
        current = "off".equals(mode) ? null : new Session(mode);
    }

    public static void setPackage(String name) {
        Session s = current;
        if (s != null) s.packageName = name;
    }

    public static void failure(Throwable error) {
        HostProcessState.failed(error);
        Session s = current;
        if (s == null || error == null) return;
        s.failed = true;
        // Distinguish linkage failures without copying the exception message or a load path.
        for (int depth = 0; depth < 8; ++depth) {
            Throwable cause = error.getCause();
            if (cause == null || cause == error) break;
            error = cause;
        }
        s.hit(Tier.ERROR, "runtime", "Uncaught#" + error.getClass().getName(), error);
    }

    public static String report() {
        Session s = current;
        return s == null ? "{\"schemaVersion\":1,\"mode\":\"off\"}" : CompatibilityReport.json(s, false);
    }

    public static void finish(String dataDir) {
        Session s = current;
        if (s == null || dataDir == null || dataDir.isEmpty()) return;
        try {
            CompatibilityReport.write(new File(dataDir), CompatibilityReport.json(s, true));
        } catch (Throwable t) {
            // Reporting must never change an application's exit status or prevent VM teardown.
            System.err.println("[Artlet][compat] Cannot write report: " + t.getClass().getName());
        }
    }

    // Only include identifiers, never a URI, an Intent, a permission value or a filesystem path.
    public static void lookup(String component, String name, Object result) {
        Session s = current;
        if (s == null) return;
        String key = safeName(name);
        s.hit(result == null ? Tier.MISSING_SERVICE : Tier.HANDLED, "lookup", component + "#" + key, null);
    }

    private static String safeName(String name) {
        if (name == null || name.isEmpty() || name.length() > 96) return "<other>";
        for (int i = 0; i < name.length(); i++) {
            char c = name.charAt(i);
            if (!(c >= 'a' && c <= 'z' || c >= 'A' && c <= 'Z' || c >= '0' && c <= '9'
                    || c == '_' || c == '.' || c == '-')) return "<other>";
        }
        return name;
    }

    /** Use fixed operation names here. Dynamic service identifiers go through lookup(). */
    public static void record(Tier tier, String component, String operation) {
        Session s = current;
        if (s != null) s.hit(tier, "host", component + "#" + operation, null);
    }

    static void registerAidl(Class<?> iface) {
        Session s = current;
        if (s == null) return;
        synchronized (s) {
            s.interfaces.put(iface.getName(), iface);
        }
    }

    // Resolve signatures only for methods we actually see. Avoid walking the whole
    // framework at APK startup. The inventory is counted separately at snapshot time.
    static void aidl(Tier tier, Method method) {
        invocation(tier, "aidl", method);
    }

    public static void invocation(Tier tier, String kind, Method method) {
        Session s = current;
        if (s == null || method.getDeclaringClass() == Object.class) return;
        String key = s.methods.computeIfAbsent(method, TelemetryLog::signature);
        s.hit(tier, kind, key, null);
    }

    private static String signature(Method method) {
        StringBuilder key = new StringBuilder(method.getDeclaringClass().getName()).append('#')
                .append(method.getName()).append('(');
        String separator = "";
        for (Class<?> parameter : method.getParameterTypes()) {
            key.append(separator).append(parameter.getTypeName());
            separator = ",";
        }
        return key.append(')').toString();
    }

    static final class Entry {
        final Tier tier;
        final String kind, api;
        final long firstMs;
        long count;
        volatile List<String> trace = Collections.emptyList();

        Entry(Tier tier, String kind, String api, long firstMs) {
            this.tier = tier;
            this.kind = kind;
            this.api = api;
            this.firstMs = firstMs;
        }

        Entry(Entry e) {
            this(e.tier, e.kind, e.api, e.firstMs);
            count = e.count;
            trace = e.trace;
        }
    }

    static final class Session {
        final String mode;
        final long startedAt = System.currentTimeMillis();
        final long startNanos = System.nanoTime();
        final Map<Method, String> methods = new ConcurrentHashMap<>();
        final Map<String, Class<?>> interfaces = new HashMap<>();
        final String hostAbi = System.getProperty("artlet.host_abi", "unknown");
        final int apiLevel = Integer.getInteger("artlet.android_api", 0);
        final boolean nativeBridge = Boolean.getBoolean("artlet.native_bridge");
        final EnumMap<Tier, Map<String, Entry>> entries = new EnumMap<>(Tier.class);
        final long[] calls = new long[Tier.values().length];
        volatile String packageName = "";
        volatile boolean failed;
        int size;
        long overflow;

        Session(String mode) {
            this.mode = mode;
            for (Tier t : Tier.values()) entries.put(t, new HashMap<>());
        }

        long elapsedMs() {
            return (System.nanoTime() - startNanos) / 1_000_000;
        }

        void hit(Tier tier, String kind, String api, Throwable failure) {
            Entry first;
            synchronized (this) {
                ++calls[tier.ordinal()];
                Map<String, Entry> byApi = entries.get(tier);
                Entry existing = byApi.get(api);
                if (existing != null) {
                    ++existing.count;
                    return;
                }
                if (size == MAX_ENTRIES) {
                    ++overflow;
                    return;
                }
                first = new Entry(tier, kind, api, elapsedMs());
                first.count = 1;
                byApi.put(api, first);
                ++size;
            }
            if (tier == Tier.HANDLED) return;
            // Class resolution, stack walking and logging can themselves enter framework code.
            // Never hold the accumulator lock for any of them.
            if ("trace".equals(mode)) {
                try {
                    first.trace = stack(failure);
                } catch (RuntimeException | LinkageError ignored) {
                    // A partially loaded framework may not be able to resolve every frame.
                }
            }
            if (tier == Tier.STUB_DEFAULT || tier == Tier.MISSING_SERVICE) {
                int split = api.indexOf('#');
                System.err.println("[Artlet][" + tier + "] " + api.substring(0, split)
                        + " -> " + api.substring(split + 1));
            }
        }
    }

    private static List<String> stack(Throwable failure) {
        StackTraceElement[] frames = (failure != null ? failure : new Throwable()).getStackTrace();
        List<String> trace = new ArrayList<>(6);
        int framework = 0;
        for (StackTraceElement frame : frames) {
            String name = frame.getClassName();
            if (name.startsWith("dev.artlet.services.") || name.startsWith("dev.artlet.window.")
                    || name.startsWith("dev.artlet.app.") || name.startsWith("dev.artlet.bootstrap.")
                    || name.startsWith("dev.artlet.webview.") || name.startsWith("java.lang.reflect.")
                    || name.startsWith("com.android.internal.") || name.contains("$Proxy")) continue;
            if ((name.startsWith("android.") || name.startsWith("java.")) && ++framework > 2) continue;
            String label = name + "." + frame.getMethodName();
            if (frame.getLineNumber() > 0) label += ":" + frame.getLineNumber();
            trace.add(label.length() > 200 ? label.substring(0, 200) : label);
            if (trace.size() == 6) break;
        }
        return trace;
    }

    public static Map<String, AtomicInteger> snapshotCounts() {
        Session s = current;
        if (s == null) return Collections.emptyMap();
        Map<String, AtomicInteger> copy = new HashMap<>();
        synchronized (s) {
            for (Map<String, Entry> group : s.entries.values()) {
                for (Entry e : group.values()) {
                    copy.put(e.tier + ":" + e.api.replace('#', ':'), new AtomicInteger((int) e.count));
                }
            }
        }
        return Collections.unmodifiableMap(copy);
    }
}
