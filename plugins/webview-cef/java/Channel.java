package dev.artlet.cef;

import android.os.Handler;

import java.io.File;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;

/** A private full-duplex socket to one OSR browser. Only workers block on I/O. */
final class Channel {
    interface Listener {
        void message(ByteBuffer data);
        void disconnected();
    }

    // Initial configuration flags shared with Browser in browser.cc.
    static final int SCRIPT = 1, DOM_STORAGE = 2, BLOCK_IMAGES = 4, PRIVATE = 16, MANAGEMENT = 32;
    private static volatile byte[] profile;
    static void configure(File root) { profile = root.getAbsolutePath().getBytes(StandardCharsets.UTF_8); }
    static native void shutdown();
    private static native long start(String program, byte[] directory, boolean gesture);
    private static native boolean send(long handle, byte[] packet);
    private static native byte[] receive(long handle);
    private static native void interrupt(long handle);
    private static native void release(long handle);

    private final Handler ui;
    private final Listener listener;
    private final ArrayBlockingQueue<byte[]> commands = new ArrayBlockingQueue<>(128);
    private final AtomicInteger queuedBytes = new AtomicInteger();
    private final AtomicInteger messageBytes = new AtomicInteger();
    private final AtomicReference<byte[]> frame = new AtomicReference<>();
    private volatile boolean stopped;
    private volatile boolean failed;
    private long handle;

    Channel(Handler ui, Listener listener, File program, boolean gesture) {
        this.ui = ui;
        this.listener = listener;
        worker("ArtletWeb-reader", () -> run(program.getAbsolutePath(), gesture));
    }

    private static Thread worker(String name, Runnable job) {
        Thread thread = new Thread(job, name);
        thread.setDaemon(true);
        thread.start();
        return thread;
    }

    void post(char opcode, int... params) {
        post(opcode, "", params);
    }

    void post(char opcode, String text, int... params) {
        if (stopped) return;
        byte[] body = text.getBytes(StandardCharsets.UTF_8);
        ByteBuffer packet = ByteBuffer.allocate(1 + 4 * params.length + body.length);
        packet.put((byte) opcode);
        for (int value : params) packet.putInt(value);
        queue(packet.put(body).array());
    }

    void onUi(Runnable action) {
        ui.post(() -> { if (!stopped) action.run(); });
    }

    void binary(char opcode, String metadata, byte[] body, int... params) {
        if (stopped) return;
        queue(encodeBinary(opcode, metadata, body, params));
    }

    boolean tryBinary(char opcode, String metadata, byte[] body, long waitMs, int... params) {
        if (stopped || failed) return false;
        return tryQueue(encodeBinary(opcode, metadata, body, params), waitMs);
    }

    private static byte[] encodeBinary(char opcode, String metadata, byte[] body, int... params) {
        byte[] json = metadata.getBytes(StandardCharsets.UTF_8);
        if (json.length > 256 * 1024) throw new IllegalArgumentException("WebView metadata too large");
        ByteBuffer packet = ByteBuffer.allocate(2 + 4 * params.length + json.length
                + (body == null ? 0 : body.length));
        packet.put((byte) opcode);
        for (int value : params) packet.putInt(value);
        packet.put(json).put((byte) 0);
        if (body != null) packet.put(body);
        return packet.array();
    }

    private boolean tryQueue(byte[] packet, long waitMs) {
        boolean message = packet[0] == 'Y';
        AtomicInteger bytes = message ? messageBytes : queuedBytes;
        int limit = (message ? 64 : 32) * 1024 * 1024;
        if (packet.length > limit) return false;
        long deadline = waitMs > 0 ? System.nanoTime() + waitMs * 1_000_000L : 0L;
        for (;;) {
            if (stopped || failed) return false;
            int current = bytes.get();
            if (current <= limit - packet.length && bytes.compareAndSet(current, current + packet.length)) {
                if (commands.offer(packet)) return true;
                bytes.addAndGet(-packet.length);
            }
            if (waitMs <= 0 || System.nanoTime() >= deadline) return false;
            try {
                Thread.sleep(10);
            } catch (InterruptedException interrupted) {
                Thread.currentThread().interrupt();
                return false;
            }
        }
    }

    private void queue(byte[] packet) {
        // Large WebMessages get a separate bounded budget, so they do not
        // starve navigation, input and cookie traffic.
        boolean message = packet[0] == 'Y';
        AtomicInteger bytes = message ? messageBytes : queuedBytes;
        int limit = (message ? 64 : 32) * 1024 * 1024;
        if (bytes.addAndGet(packet.length) > limit || !commands.offer(packet)) {
            bytes.addAndGet(-packet.length);
            failed = true;
            abort();
        }
    }

    private synchronized void abort() {
        if (handle != 0) interrupt(handle);
    }

    void close() {
        stopped = true;
        frame.set(null);
        abort();
    }

    private void writeLoop(long fd) {
        try {
            while (!stopped && !failed) {
                byte[] packet = commands.take();
                (packet[0] == 'Y' ? messageBytes : queuedBytes).addAndGet(-packet.length);
                if (!send(fd, packet)) break;
            }
        } catch (InterruptedException done) {
            Thread.currentThread().interrupt();
        } finally {
            interrupt(fd);
        }
    }

    private void run(String program, boolean gesture) {
        long fd = start(program, profile, gesture);
        synchronized (this) { handle = fd; }
        if (fd != 0) {
            Thread writer = worker("ArtletWeb-writer", () -> writeLoop(fd));
            try {
                while (!stopped && !failed) {
                    byte[] packet = receive(fd);
                    if (packet == null) break;
                    if (packet[0] == 'F') {
                        if (frame.getAndSet(packet) == null) ui.post(() -> deliver(frame.getAndSet(null)));
                    } else {
                        ui.post(() -> deliver(packet));
                    }
                }
            } finally {
                synchronized (this) { handle = 0; }
                interrupt(fd);
                writer.interrupt();
                // Don't let an unrelated interrupt release an fd still in use by send().
                boolean interrupted = false;
                while (writer.isAlive()) {
                    try {
                        writer.join();
                    } catch (InterruptedException done) {
                        interrupted = true;
                    }
                }
                release(fd);
                if (interrupted) Thread.currentThread().interrupt();
            }
        }
        if (!stopped) ui.post(() -> {
            if (!stopped) listener.disconnected();
        });
    }

    private void deliver(byte[] packet) {
        if (!stopped && packet != null) listener.message(ByteBuffer.wrap(packet));
    }
}
