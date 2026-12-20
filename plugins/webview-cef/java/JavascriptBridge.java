package dev.artlet.cef;

import android.webkit.JavascriptInterface;

import org.json.JSONArray;
import org.json.JSONException;

import java.lang.reflect.Method;
import java.lang.reflect.Modifier;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ThreadPoolExecutor;
import java.util.concurrent.TimeUnit;

/** Resolve the allowed surface when Java registers an object, never from a page-supplied class. */
final class JavascriptBridge {
    private static final class Binding {
        final Object object;
        final Map<String, List<Method>> methods = new LinkedHashMap<>();

        Binding(Object object) {
            this.object = object;
            for (Method m : object.getClass().getMethods()) {
                if (!m.isAnnotationPresent(JavascriptInterface.class) || m.isSynthetic()
                        || !Modifier.isPublic(m.getModifiers()) || Modifier.isStatic(m.getModifiers())
                        || !supported(m.getReturnType())) continue;
                boolean ok = true;
                for (Class<?> type : m.getParameterTypes()) ok &= supported(type);
                if (!ok) continue;
                // Kotlin and anonymous bridge classes are often package-private.
                m.setAccessible(true);
                methods.computeIfAbsent(m.getName(), key -> new ArrayList<>()).add(m);
            }
        }
    }

    private static boolean supported(Class<?> type) {
        return type.isPrimitive() || type == String.class || type == Boolean.class
                || type == Integer.class || type == Double.class || type == Long.class
                || type == Float.class || type == Short.class || type == Byte.class;
    }

    private final Map<String, Binding> objects = new ConcurrentHashMap<>();
    private final ThreadPoolExecutor executor = new ThreadPoolExecutor(1, 1, 0, TimeUnit.SECONDS,
            new ArrayBlockingQueue<>(8), task -> {
                Thread t = new Thread(task, "ArtletWeb-JavaBridge");
                t.setDaemon(true);
                return t;
            });

    JavascriptBridge(Map<String, Object> registered) {
        registered.forEach((name, object) -> {
            Binding binding = new Binding(object);
            if (!binding.methods.isEmpty() && !name.equals("__proto__")) objects.put(name, binding);
        });
    }

    String description() {
        JSONArray result = new JSONArray();
        objects.forEach((name, binding) -> {
            JSONArray names = new JSONArray().put(name);
            for (String method : binding.methods.keySet()) names.put(method);
            result.put(names);
        });
        return result.toString();
    }

    void invoke(Channel channel, int id, String request) {
        long deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(3);
        try {
            executor.execute(() -> {
                if (System.nanoTime() - deadline >= 0) return;
                String reply = "";
                try {
                    reply = call(new JSONArray(request));
                } catch (ReflectiveOperationException | JSONException | RuntimeException ignored) {
                    // No Java exception, URLs or arguments cross back to the page or logs.
                }
                if ("1".equals(System.getenv("ARTLET_WEBVIEW_DIAGNOSTICS"))) {
                    System.err.println(reply.isEmpty() ? "[Artlet][CEF] bridge rejected" : "[Artlet][CEF] bridge ok");
                }
                if (!executor.isShutdown()) channel.post('b', reply.length() <= 262144 ? reply : "", id);
            });
        } catch (java.util.concurrent.RejectedExecutionException full) {
            channel.post('b', "", id);
        }
    }

    void revokeChanged(Map<String, Object> current) {
        objects.entrySet().removeIf(e -> current.get(e.getKey()) != e.getValue().object);
    }

    void close() {
        objects.clear();
        executor.shutdownNow();
    }

    private String call(JSONArray args) throws JSONException, ReflectiveOperationException {
        Binding binding = objects.get(args.getString(0));
        if (binding == null) return "";
        List<Method> methods = binding.methods.get(args.getString(1));
        if (methods == null) return "";
        for (Method method : methods) {
            Class<?>[] types = method.getParameterTypes();
            if (types.length != args.length() - 2) continue;
            Object[] values = new Object[types.length];
            try {
                for (int i = 0; i < types.length; ++i) values[i] = convert(types[i], args.get(i + 2));
            } catch (IllegalArgumentException badOverload) {
                continue;
            }
            Object value = method.invoke(binding.object, values);
            if (method.getReturnType() == void.class) return "[null,true]";
            if (value instanceof Character) value = value.toString();
            return new JSONArray().put(value == null ? org.json.JSONObject.NULL : value).toString();
        }
        return "";
    }

    private static Object convert(Class<?> type, Object value) {
        if (value == org.json.JSONObject.NULL && !type.isPrimitive()) return null;
        // Match WebView's primitive argument coercions. JSON null, booleans
        // and strings all map to zero for primitive numeric parameters.
        if (type == String.class) {
            if (value instanceof String || value instanceof Boolean) return value.toString();
            if (value instanceof Number) {
                try {
                    return org.json.JSONObject.numberToString((Number) value);
                } catch (JSONException invalid) {
                    throw new IllegalArgumentException(invalid);
                }
            }
        }
        if (type == boolean.class || type == Boolean.class) return Boolean.TRUE.equals(value);
        if (type.isPrimitive() && (value == org.json.JSONObject.NULL || value instanceof Boolean
                || value instanceof String)) value = 0;
        if (type == char.class && value instanceof Number) return (char) ((Number) value).intValue();
        if (value instanceof Number) {
            Number n = (Number) value;
            if (type == int.class || type == Integer.class) return n.intValue();
            if (type == long.class || type == Long.class) return n.longValue();
            if (type == double.class || type == Double.class) return n.doubleValue();
            if (type == float.class || type == Float.class) return n.floatValue();
            if (type == short.class || type == Short.class) return n.shortValue();
            if (type == byte.class || type == Byte.class) return n.byteValue();
        }
        throw new IllegalArgumentException();
    }
}
