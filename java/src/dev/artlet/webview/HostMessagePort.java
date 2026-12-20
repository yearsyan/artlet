package dev.artlet.webview;

import android.os.Handler;
import android.os.Looper;
import android.webkit.WebMessage;
import android.webkit.WebMessagePort;

import java.util.ArrayDeque;
import java.util.HashSet;
import java.util.Objects;
import java.util.function.Consumer;

/**
 * A pair belongs to the two endpoints, not to the WebView that created it.
 * Moving an endpoint replaces its Java handle, preserving undelivered messages.
 * Remote endpoints use exactly the same queue as local application callbacks.
 */
final class HostMessagePort extends WebMessagePort {
    // A single transfer can atomically move endpoints from several unrelated pairs.
    private static final Object LOCK = new Object();
    private HostMessagePort peer;
    private ArrayDeque<HostMessage> queue = new ArrayDeque<>();
    private Handler handler;
    private Consumer<HostMessage> receiver;
    private Runnable disconnected;
    private boolean started, transferred, closed;

    private HostMessagePort() {}

    static HostMessagePort[] pair() {
        HostMessagePort a = new HostMessagePort(), b = new HostMessagePort();
        a.peer = b;
        b.peer = a;
        return new HostMessagePort[]{a, b};
    }

    static HostMessagePort require(Object value) {
        if (!(value instanceof HostMessagePort)) throw new IllegalArgumentException("Invalid message port");
        return (HostMessagePort) value;
    }

    private void checkOpen() {
        if (transferred || closed) throw new IllegalStateException("Port is transferred or closed");
    }

    static HostMessage transfer(HostMessage message, HostMessagePort sender) {
        synchronized (LOCK) {
            HashSet<HostMessagePort> seen = new HashSet<>();
            for (HostMessagePort port : message.ports) {
                port.checkOpen();
                if (port == sender || port.started || !seen.add(port)) {
                    throw new IllegalStateException("Cannot transfer a sending, started or repeated port");
                }
            }
            HostMessagePort[] moved = new HostMessagePort[message.ports.length];
            for (int i = 0; i < moved.length; ++i) {
                HostMessagePort old = message.ports[i], next = new HostMessagePort();
                next.queue = old.queue;
                next.peer = old.peer;
                if (next.peer != null) next.peer.peer = next;
                old.transferred = true;
                old.queue = null;
                old.peer = null;
                moved[i] = next;
            }
            return new HostMessage(message.text, message.bytes, moved);
        }
    }

    @Override public void postMessage(WebMessage message) { post(HostMessage.from(message)); }

    void post(HostMessage message) {
        synchronized (LOCK) {
            checkOpen();
            HostMessage delivered = transfer(message, this);
            started = true;
            if (peer != null) {
                peer.queue.addLast(delivered);
                peer.dispatch();
            } else {
                delivered.discard();
            }
        }
    }

    @Override public void setWebMessageCallback(WebMessageCallback callback) {
        setWebMessageCallback(callback, null);
    }

    @Override public void setWebMessageCallback(WebMessageCallback callback, Handler handler) {
        Objects.requireNonNull(callback);
        listen(handler, message -> {
            // Framework WebMessage has no ArrayBuffer representation.
            if (message.bytes == null) {
                callback.onMessage(this, new WebMessage(message.text, message.ports));
            } else {
                message.discard();
            }
        }, null);
    }

    void listen(Handler target, Consumer<HostMessage> callback, Runnable onDisconnect) {
        synchronized (LOCK) {
            checkOpen();
            started = true;
            handler = target != null ? target : new Handler(Looper.getMainLooper());
            receiver = callback;
            disconnected = onDisconnect;
            dispatch();
            if (peer == null && disconnected != null) handler.post(disconnected);
        }
    }

    private void dispatch() {
        if (receiver == null) return;
        while (!queue.isEmpty()) {
            HostMessage message = queue.removeFirst();
            Consumer<HostMessage> target = receiver;
            boolean sent = handler.post(() -> {
                synchronized (LOCK) {
                    if (closed) {
                        message.discard();
                        return;
                    }
                }
                target.accept(message);
            });
            if (!sent) message.discard();
        }
    }

    @Override public void close() {
        synchronized (LOCK) {
            if (transferred) throw new IllegalStateException("Port was transferred");
            if (closed) return;
            closed = true;
            while (!queue.isEmpty()) queue.removeFirst().discard();
            receiver = null;
            disconnected = null;
            if (peer != null) {
                peer.peer = null;
                if (peer.disconnected != null) peer.handler.post(peer.disconnected);
                peer = null;
            }
        }
    }
}
