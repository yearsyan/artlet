package dev.artlet.webview;

import android.net.Uri;
import android.os.Handler;
import android.os.Looper;
import android.webkit.WebView;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.nio.charset.StandardCharsets;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.function.BiConsumer;
import java.util.function.Consumer;

/** One per WebView. A frame can host many successive documents with distinct capabilities. */
final class WebMessageRouter implements WebEngine.Messaging {
    interface Listener {
        void receive(WebView view, HostMessage message, Uri origin, boolean main, Reply reply);
    }

    interface Outcome {
        void complete(int error, String value);
    }

    static final class Reply {
        private final Handler ui;
        Object peer;
        Consumer<HostMessage> send;
        BiConsumer<String, Outcome> execute;

        Reply(Handler ui) { this.ui = ui; }

        void evaluate(String script, Outcome result) {
            if (execute != null) execute.accept(script, result);
            else if (result != null) ui.post(() -> result.complete(1, null));
        }

        void revoke() {
            send = null;
            execute = null;
        }
    }

    private static final class Binding {
        final String name, script;
        final String[] rules;
        final Listener listener;
        final int world, event;

        Binding(String name, String script, String[] rules, Listener listener, int world, int event) {
            this.world = world;
            this.event = event;
            this.name = name;
            this.script = script;
            this.rules = MessageOrigins.rules(rules);
            this.listener = listener;
        }
    }

    private final WebView view;
    private final Handler ui;
    private final BiConsumer<String, byte[]> send;
    private final Runnable changed;
    private final Map<String, Integer> worlds = new HashMap<>();
    private final Map<Integer, Binding> bindings = new LinkedHashMap<>();
    private final Map<String, Document> documents = new HashMap<>();
    private Document main;
    private int nextBinding;

    WebMessageRouter(WebView view, BiConsumer<String, byte[]> send, Runnable changed) {
        this.view = view;
        // View's superclass constructor can create the provider before
        // WebView has assigned its own mWebViewThread field.
        this.ui = new Handler(Looper.myLooper());
        this.send = send;
        this.changed = changed;
    }

    int world(String name) {
        if (name.isEmpty()) return 0;
        return worlds.computeIfAbsent(name, key -> worlds.size() + 1);
    }

    void addListener(String name, String[] rules, int world, Listener listener) {
        if (name == null || name.isEmpty() || find(name, world) != 0) {
            throw new IllegalArgumentException("Empty or duplicate WebMessage listener name");
        }
        bindings.put(++nextBinding, new Binding(name, null, rules, listener, world, 0));
        changed.run();
    }

    private int find(String name, int world) {
        for (Map.Entry<Integer, Binding> entry : bindings.entrySet()) {
            if (entry.getValue().world == world && name.equals(entry.getValue().name)) return entry.getKey();
        }
        return 0;
    }

    void removeListener(String name, int world) { remove(find(name, world)); }

    Runnable addScript(String script, String[] rules, int world, int event) {
        if (event != 0 && event != 1) throw new IllegalArgumentException("Unknown injection event");
        int id = ++nextBinding;
        bindings.put(id, new Binding(null, script, rules, null, world, event));
        changed.run();
        return () -> remove(id);
    }

    private void remove(int id) {
        if (bindings.remove(id) == null) return;
        for (Document doc : documents.values()) {
            Reply old = doc.replies.remove(id);
            if (old != null) old.revoke();
        }
        changed.run();
    }

    @Override public String bindings() {
        // Stable, per-view numeric ids keep app-provided names out of DevTools
        // world names and allow the same object name in independent worlds.
        Map<String, JSONArray> groups = new LinkedHashMap<>();
        groups.put("0", new JSONArray());
        bindings.forEach((id, binding) -> groups.computeIfAbsent(Integer.toString(binding.world), k -> new JSONArray())
                .put(new JSONArray().put(id).put(binding.name).put(binding.script)
                        .put(new JSONArray(java.util.Arrays.asList(binding.rules))).put(binding.event)));
        return new JSONObject(groups).toString();
    }

    void post(HostMessage message, Uri targetOrigin) {
        String target = MessageOrigins.target(targetOrigin);
        HostMessage moved = HostMessagePort.transfer(message, null);
        if (main != null && ("*".equals(target) || main.origin.equals(target))) {
            main.send("window", 0, moved);
        } else {
            moved.discard();
        }
    }

    // The browser supplies the frame id and main flag. The renderer assigns a
    // new token and captures the security origin before running any page code.
    @Override public void receive(String packet) { receive(packet, null); }

    @Override public void receive(String packet, byte[] body) {
        int first = packet.indexOf('\0'), second = packet.indexOf('\0', first + 1);
        if (first <= 0 || second < 0 || second + 1 >= packet.length()) return;
        String frame = packet.substring(0, first + 1);
        String route = packet.substring(0, second + 1);
        char op = packet.charAt(second + 1);
        if (op == 'D') {
            documents.values().removeIf(doc -> {
                if (!doc.route.startsWith(frame)) return false;
                doc.close();
                return true;
            });
            return;
        }
        // A renderer owns a distinct V8 context for each (frame, world).
        // The token also includes a generation to reject stale messages.
        int dot = packet.indexOf('.', first + 1);
        if (dot <= first + 1 || dot >= second) return;
        int world;
        try {
            world = Integer.parseInt(packet.substring(first + 1, dot));
        } catch (NumberFormatException invalid) {
            return;
        }
        String key = packet.substring(0, dot);
        Document doc = documents.get(key);
        if (op == 'M' || op == 'F') {
            if (doc != null) doc.close();
            doc = new Document(route, packet.substring(second + 2), world, op == 'M');
            documents.put(key, doc);
            if (doc.mainFrame && world == 0) main = doc;
        } else if (doc != null && doc.route.equals(route)) {
            if (op == '-') {
                documents.remove(key);
                doc.close();
            } else if (op == ':') {
                try {
                    doc.receive(new JSONObject(packet.substring(second + 2)), body);
                } catch (JSONException invalid) {
                    WebEngineLoader.report("invalid message", invalid);
                }
            }
        }
    }

    @Override public void reset() {
        main = null;
        for (Document doc : documents.values()) doc.close();
        documents.clear();
    }

    void destroy() {
        reset();
        bindings.clear();
        worlds.clear();
    }

    private final class Document {
        private final String route, origin;
        private final int world;
        private final boolean mainFrame;
        private final Map<Integer, Outcome> evaluations = new HashMap<>();
        private final Map<Integer, Reply> replies = new HashMap<>();
        private final Map<Integer, HostMessagePort> ports = new HashMap<>();
        private int nextPort, nextEvaluation;
        private boolean closed;

        Document(String route, String origin, int world, boolean mainFrame) {
            this.world = world;
            this.mainFrame = mainFrame;
            this.route = route;
            this.origin = origin;
        }

        void close() {
            closed = true;
            if (main == this) main = null;
            for (Outcome callback : evaluations.values()) ui.post(() -> callback.complete(1, null));
            evaluations.clear();
            for (Reply reply : replies.values()) reply.revoke();
            replies.clear();
            for (HostMessagePort port : ports.values()) port.close();
            ports.clear();
        }

        private void attach(int id, HostMessagePort endpoint) {
            ports.put(id, endpoint);
            endpoint.listen(ui, message -> send("port", id, message), () -> {
                if (ports.remove(id) != null) send("close", id, null);
            });
        }

        void send(String kind, int id, HostMessage message) {
            if (closed) return;
            try {
                JSONObject packet = new JSONObject().put("kind", kind).put("id", id);
                if (message != null) {
                    JSONArray ids = new JSONArray();
                    for (HostMessagePort port : message.ports) {
                        attach(++nextPort, port);
                        ids.put(nextPort);
                    }
                    packet.put("ports", ids);
                    packet.put("binary", message.bytes != null);
                }
                byte[] body = message == null ? null : message.bytes;
                if (message != null && body == null) {
                    body = (message.text == null ? "" : message.text).getBytes(StandardCharsets.UTF_8);
                }
                send.accept(route + packet, body);
            } catch (JSONException impossible) {
                throw new IllegalStateException(impossible);
            }
        }

        void evaluate(String script, Outcome result) {
            int id = result == null ? 0 : ++nextEvaluation;
            if (result != null) evaluations.put(id, result);
            send("execute", id, new HostMessage(script, null, new HostMessagePort[0]));
        }

        void receive(JSONObject packet, byte[] body) throws JSONException {
            int id = packet.getInt("id");
            String kind = packet.getString("kind");
            if ("result".equals(kind)) {
                Outcome result = evaluations.remove(id);
                if (result != null) result.complete(packet.getInt("error"), packet.optString("value", "null"));
                return;
            }
            HostMessagePort destination = ports.get(id);
            Binding binding = bindings.get(id);
            if ("close".equals(kind)) {
                if (destination != null) ports.remove(id).close();
                return;
            }
            boolean listener = "listener".equals(kind);
            if (listener) {
                if (binding == null || binding.world != world || binding.listener == null
                        || !MessageOrigins.matches(binding.rules, origin)) return;
            } else if (!"port".equals(kind) || destination == null) return;

            if (body == null) return;
            byte[] bytes = packet.getBoolean("binary") ? body : null;
            String text = bytes == null ? new String(body, StandardCharsets.UTF_8) : null;
            JSONArray ids = packet.getJSONArray("ports");
            // Validate the full transfer before taking ownership of any port.
            // Page-created ports use negative ids, scoped to this document.
            HashSet<Integer> seen = new HashSet<>();
            for (int i = 0; i < ids.length(); ++i) {
                int port = ids.getInt(i);
                if (port >= 0 || ports.containsKey(port) || !seen.add(port)) return;
            }
            HostMessagePort[] incoming = new HostMessagePort[ids.length()];
            for (int i = 0; i < incoming.length; ++i) {
                HostMessagePort[] pair = HostMessagePort.pair();
                attach(ids.getInt(i), pair[0]);
                incoming[i] = pair[1];
            }
            HostMessage message = new HostMessage(text, bytes, incoming);
            if (!listener) {
                destination.post(message);
                return;
            }
            Reply reply = replies.computeIfAbsent(id, key -> {
                Reply result = new Reply(ui);
                result.send = value -> send("reply", key, value);
                result.execute = this::evaluate;
                return result;
            });
            String source = origin.startsWith("file:") || origin.startsWith("content:") ? "null" : origin;
            binding.listener.receive(view, message, Uri.parse(source), mainFrame, reply);
        }
    }
}
