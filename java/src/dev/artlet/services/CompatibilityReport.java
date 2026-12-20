package dev.artlet.services;

import org.json.JSONObject;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.lang.reflect.Method;
import java.lang.reflect.Modifier;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Comparator;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.TreeMap;

import dev.artlet.services.TelemetryLog.Entry;
import dev.artlet.services.TelemetryLog.Session;
import dev.artlet.services.TelemetryLog.Tier;

/** The control RPC and the final file share the same versioned snapshot. */
final class CompatibilityReport {
    private CompatibilityReport() {}

    static String json(Session session, boolean finished) {
        List<Entry> entries = new ArrayList<>();
        Map<String, Class<?>> registered;
        long[] counts;
        long overflow, duration;
        synchronized (session) {
            for (Map<String, Entry> group : session.entries.values()) {
                for (Entry e : group.values()) entries.add(new Entry(e));
            }
            registered = new TreeMap<>(session.interfaces);
            counts = session.calls.clone();
            overflow = session.overflow;
            duration = session.elapsedMs();
        }
        boolean nativeEnabled = false;
        long nativeOverflow = 0;
        if (session.nativeBridge) {
            try {
                String[] nativeRows = TelemetryLog.nativeSnapshot();
                for (String encoded : nativeRows) {
                    String[] row = encoded.split(" ", 3);
                    Entry e = new Entry(Tier.valueOf(row[1]), "native", row[2], -1);
                    e.count = Long.parseLong(row[0]);
                    if ("-".equals(e.api)) nativeOverflow += e.count;
                    else entries.add(e);
                    counts[e.tier.ordinal()] += e.count;
                }
                nativeEnabled = true;
            } catch (UnsatisfiedLinkError unavailable) {
                // An older NativeBridge may be in use. Java diagnostics still work.
            }
        }
        try {
            for (String encoded : HostProcfs.fileMisses()) {
                int split = encoded.indexOf(' ');
                long count = Long.parseLong(encoded.substring(0, split));
                Entry e = new Entry(Tier.MISSING_FILE, "file", encoded.substring(split + 1), -1);
                e.count = count;
                if ("-".equals(e.api)) nativeOverflow += count;
                else entries.add(e);
                counts[e.tier.ordinal()] += count;
            }
        } catch (UnsatisfiedLinkError unavailable) {
            // Standalone framework tests without an APK host.
        }
        entries.sort(Comparator.comparing((Entry e) -> e.tier == Tier.HANDLED)
                .thenComparing(Comparator.comparingLong((Entry e) -> e.count).reversed())
                .thenComparing(e -> e.api).thenComparing(e -> e.tier));

        Map<String, Object> root = new LinkedHashMap<>();
        root.put("schemaVersion", 1);
        root.put("packageName", session.packageName);
        root.put("hostAbi", session.hostAbi);
        root.put("apiLevel", session.apiLevel);
        root.put("mode", session.mode);
        root.put("nativeEnabled", nativeEnabled);
        root.put("startedAtMs", session.startedAt);
        root.put("durationMs", duration);
        root.put("finished", finished);
        root.put("uncaughtError", session.failed);
        Map<String, Long> tiers = new LinkedHashMap<>();
        long calls = 0;
        for (Tier tier : Tier.values()) {
            long n = counts[tier.ordinal()];
            tiers.put(tier.name(), n);
            calls += n;
        }

        Set<String> seen = new HashSet<>(), gaps = new HashSet<>();
        Map<String, Integer> exercised = new TreeMap<>(), aidlGaps = new TreeMap<>();
        List<Map<String, Object>> rows = new ArrayList<>();
        for (Entry e : entries) {
            boolean first = seen.add(e.api);
            boolean gap = e.tier != Tier.HANDLED && e.tier != Tier.DENIED && gaps.add(e.api);
            if (e.kind.equals("aidl")) {
                String owner = e.api.substring(0, e.api.indexOf('#'));
                if (first) exercised.merge(owner, 1, Integer::sum);
                if (gap) aidlGaps.merge(owner, 1, Integer::sum);
            }
            Map<String, Object> row = new LinkedHashMap<>();
            row.put("api", e.api);
            row.put("kind", e.kind);
            row.put("tier", e.tier.name());
            row.put("calls", e.count);
            if (e.firstMs >= 0) row.put("firstMs", e.firstMs);
            if (!e.trace.isEmpty()) row.put("trace", e.trace);
            rows.add(row);
        }

        Map<String, Object> summary = new LinkedHashMap<>();
        summary.put("calls", calls);
        summary.put("callsByTier", tiers);
        summary.put("observedApis", seen.size());
        summary.put("missingFileAccesses", counts[Tier.MISSING_FILE.ordinal()]);
        summary.put("apisWithGaps", gaps.size());
        summary.put("overflowCalls", overflow);
        summary.put("nativeOverflowCalls", nativeOverflow);
        root.put("summary", summary);

        // Count a method once even if some inputs were handled and others fell back.
        // Only installed AIDL interfaces have a well-defined denominator.
        int total = 0, used = 0, missing = 0;
        Map<String, Object> interfaces = new TreeMap<>();
        for (Map.Entry<String, Class<?>> item : registered.entrySet()) {
            String name = item.getKey();
            int count = 0;
            for (Method method : item.getValue().getDeclaredMethods()) {
                int flags = method.getModifiers();
                if (Modifier.isPublic(flags) && !Modifier.isStatic(flags) && !"asBinder".equals(method.getName())) {
                    ++count;
                }
            }
            int n = exercised.getOrDefault(name, 0), g = aidlGaps.getOrDefault(name, 0);
            interfaces.put(name, coverage(count, n, g));
            total += count;
            used += n;
            missing += g;
        }
        Map<String, Object> aidl = coverage(total, used, missing);
        aidl.put("interfaces", interfaces);
        root.put("aidl", aidl);
        root.put("entries", rows);
        return new JSONObject(root).toString();
    }

    private static Map<String, Object> coverage(int declared, int exercised, int gaps) {
        Map<String, Object> result = new LinkedHashMap<>();
        result.put("declared", declared);
        result.put("exercised", exercised);
        result.put("withGaps", gaps);
        return result;
    }

    private static native boolean writeHostReport(String json) throws IOException;

    static void write(File directory, String json) throws IOException {
        try {
            if (writeHostReport(json)) return;
        } catch (UnsatisfiedLinkError ignored) {
            // Early failure before virtual_files JNI registration.
        }
        File target = new File(directory, "artlet-compat.json");
        File tmp = File.createTempFile(".artlet-compat-", ".tmp", directory);
        try {
            if (!tmp.setReadable(false, false) || !tmp.setReadable(true, true)
                    || !tmp.setWritable(false, false) || !tmp.setWritable(true, true)) {
                throw new IOException("cannot restrict report permissions");
            }
            try (FileOutputStream out = new FileOutputStream(tmp)) {
                out.write(json.getBytes(StandardCharsets.UTF_8));
            }
            if (!tmp.renameTo(target)) throw new IOException("report rename failed");
        } finally {
            tmp.delete();
        }
    }
}
