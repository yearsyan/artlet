package dev.artlet.window;

import android.os.Looper;
import android.view.InputEvent;
import android.view.MotionEvent;

import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;

/** Connects AttachedSurfaceControl.getInputTransferToken() to this window's input route. */
final class HostInputReceiver {
    private static native boolean nativeHasChannels();
    private static native void nativeAttach(long root, Object token);
    private static native void nativeDetach(long root);
    private static native boolean nativeDispatch(long root, InputEvent event, int action, float x, float y);
    private final long root;
    private Object receiver, peer, token;

    private HostInputReceiver(long root) { this.root = root; }

    private static void set(Class<?> cls, Object target, String field, Object value)
            throws ReflectiveOperationException {
        Field f = cls.getDeclaredField(field);
        f.setAccessible(true);
        f.set(target, value);
    }

    static HostInputReceiver attach(long root, Object viewRoot, Object unsafe, Method allocate) {
        if (root == 0) return null;
        boolean channels;
        try {
            channels = nativeHasChannels();
        } catch (UnsatisfiedLinkError noBridge) {
            return null;
        }
        HostInputReceiver route = new HostInputReceiver(root);
        try {
            Class<?> type = Class.forName("android.view.ViewRootImpl$WindowInputEventReceiver");
            if (channels) {
                Class<?> channel = Class.forName("android.view.InputChannel");
                Object[] pair = (Object[]) channel.getMethod("openInputChannelPair", String.class)
                        .invoke(null, "ArtletRoot:" + root);
                route.peer = pair[0];
                Constructor<?> ctor = type.getDeclaredConstructor(viewRoot.getClass(), channel,
                        Looper.class, Class.forName("android.graphics.HardwareRenderer"));
                ctor.setAccessible(true);
                route.token = Class.forName("android.window.InputTransferToken")
                        .getConstructor(android.os.IBinder.class)
                        .newInstance(channel.getMethod("getToken").invoke(pair[1]));
                // nativeInit takes ownership of the receiving channel.
                route.receiver = ctor.newInstance(viewRoot, pair[1], Looper.myLooper(), null);
            } else {
                // Darwin's AOSP HostRuntime omits the InputChannel and InputEventReceiver JNI.
                // The host queue owns delivery. Expose its local Binder via the same Java API.
                route.receiver = allocate.invoke(unsafe, type);
                Class<?> tokenType = Class.forName("android.window.InputTransferToken");
                route.token = tokenType.getConstructor().newInstance();
                set(type.getSuperclass(), route.receiver, "mReceiverPtr",
                        tokenType.getField("mNativeObject").getLong(route.token));
            }
            set(viewRoot.getClass(), viewRoot, "mInputEventReceiver", route.receiver);
            nativeAttach(root, route.token);
            return route;
        } catch (ReflectiveOperationException | LinkageError e) {
            route.close();
            System.err.println("[Artlet] Input channel unavailable: " +
                    (e.getCause() == null ? e : e.getCause()));
            return null;
        }
    }

    // Convert a copy so that framework dispatch keeps the original event.
    private static MotionEvent localMotion(MotionEvent event, float left, float top, float sx, float sy) {
        MotionEvent copy = MotionEvent.obtain(event);
        copy.offsetLocation(-left, -top);
        if (sx != 1 || sy != 1) {
            android.graphics.Matrix matrix = new android.graphics.Matrix();
            matrix.setScale(1 / sx, 1 / sy);
            copy.transform(matrix);
        }
        return copy;
    }

    boolean dispatch(InputEvent event) {
        if (event instanceof MotionEvent) {
            MotionEvent motion = (MotionEvent) event;
            return nativeDispatch(root, event, motion.getActionMasked(), motion.getX(), motion.getY());
        }
        return nativeDispatch(root, event, -1, 0, 0);
    }

    void close() {
        nativeDetach(root);
        try {
            if (receiver != null) {
                Class<?> type = Class.forName("android.view.InputEventReceiver");
                if (peer == null) set(type, receiver, "mReceiverPtr", 0L);
                else type.getMethod("dispose").invoke(receiver);
            }
            if (peer != null) peer.getClass().getMethod("dispose").invoke(peer);
        } catch (ReflectiveOperationException e) {
            System.err.println("[Artlet] Input channel close: " + e);
        }
        receiver = peer = token = null;
    }
}
