package android.view;

// Compile-only declarations of hidden framework APIs. AOSP owns the class.
public final class InputQueue {
    public InputQueue() {}
    public native void sendInputEvent(InputEvent event, Object token, boolean predispatch,
            FinishedInputEventCallback callback);
    public native void dispose();

    public interface Callback {
        void onInputQueueCreated(InputQueue queue);
        void onInputQueueDestroyed(InputQueue queue);
    }

    public interface FinishedInputEventCallback {
        void onFinishedInputEvent(Object token, boolean handled);
    }
}
