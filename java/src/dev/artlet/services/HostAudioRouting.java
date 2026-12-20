package dev.artlet.services;

import android.media.AudioDeviceInfo;
import android.media.AudioRouting;
import android.os.Handler;
import android.os.Looper;

import java.lang.reflect.Array;
import java.lang.reflect.Constructor;
import java.util.Collections;
import java.util.IdentityHashMap;
import java.util.List;
import java.util.Map;

/** One built-in endpoint per direction, shared with the native PCM device model. */
public final class HostAudioRouting implements AudioRouting {
    private final AudioDeviceInfo endpoint;
    private final Map<OnRoutingChangedListener, Handler> listeners = new IdentityHashMap<>();
    private AudioDeviceInfo preferred;
    private boolean running;
    private boolean released;

    // AudioDeviceInfo has no public SDK constructor. Build a framework audio port
    // with the same device IDs that AAudio exposes for the default route.
    private HostAudioRouting(boolean input, boolean active) throws ReflectiveOperationException {
        Class<?> handle = Class.forName("android.media.AudioHandle");
        Class<?> port = Class.forName("android.media.AudioDevicePort");
        Class<?> gain = Class.forName("android.media.AudioGain");
        Object gains = Array.newInstance(gain, 0);
        Constructor<?> handleCtor = handle.getDeclaredConstructor(int.class);
        Constructor<?> portCtor = port.getDeclaredConstructor(handle, String.class,
                int[].class, int[].class, int[].class, int[].class, gains.getClass(),
                int.class, String.class, int[].class, int[].class);
        handleCtor.setAccessible(true);
        portCtor.setAccessible(true);
        Object device = portCtor.newInstance(handleCtor.newInstance(input ? 2 : 1),
                input ? "Built-in microphone" : "Built-in speaker",
                new int[] {44100, 48000}, new int[] {input ? 16 : 12}, new int[0],
                new int[] {2, 3, 4, 21, 22}, gains, input ? 0x80000004 : 2, "",
                new int[0], new int[0]);
        endpoint = AudioDeviceInfo.class.getConstructor(port).newInstance(device);
        running = active;
    }

    @Override public synchronized boolean setPreferredDevice(AudioDeviceInfo device) {
        if (released || (device != null && (device.getId() != endpoint.getId()
                || device.getType() != endpoint.getType()
                || device.isSource() != endpoint.isSource()))) return false;
        preferred = device;
        return true;
    }

    @Override public synchronized AudioDeviceInfo getPreferredDevice() { return preferred; }
    @Override public synchronized AudioDeviceInfo getRoutedDevice() { return running ? endpoint : null; }
    public synchronized List<AudioDeviceInfo> getRoutedDevices() {
        return running ? Collections.singletonList(endpoint) : Collections.emptyList();
    }

    @Override public synchronized void addOnRoutingChangedListener(
            OnRoutingChangedListener listener, Handler handler) {
        if (listener != null && !released && !listeners.containsKey(listener)) {
            listeners.put(listener, handler != null ? handler : new Handler(Looper.getMainLooper()));
        }
    }

    @Override public synchronized void removeOnRoutingChangedListener(OnRoutingChangedListener listener) {
        listeners.remove(listener);
    }

    // Called by the OpenSL bridge. Only dispatch app callbacks on the requested looper.
    private synchronized void update(boolean active, boolean release) {
        if (release) {
            listeners.clear();
            preferred = null;
            released = true;
        }
        if (running == active) return;
        running = active;
        listeners.forEach((listener, handler) -> handler.post(() -> {
            synchronized (HostAudioRouting.this) {
                if (listeners.get(listener) != handler) return;
            }
            listener.onRoutingChanged(this);
        }));
    }
}
