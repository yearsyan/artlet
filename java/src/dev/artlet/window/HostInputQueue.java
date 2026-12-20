package dev.artlet.window;

import android.view.InputEvent;
import android.view.InputQueue;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import com.android.internal.view.RootViewSurfaceTaker;

/** The native post-IME input stage for a window that called Window.takeInputQueue. */
final class HostInputQueue {
    private final View root;
    private final InputQueue.Callback callback;
    private final InputQueue queue = new InputQueue();
    private boolean disposed;

    static HostInputQueue attach(View root) {
        if (!(root instanceof RootViewSurfaceTaker)) return null;
        InputQueue.Callback callback = ((RootViewSurfaceTaker) root).willYouTakeTheInputQueue();
        return callback == null ? null : new HostInputQueue(root, callback);
    }

    private HostInputQueue(View root, InputQueue.Callback callback) {
        this.root = root;
        this.callback = callback;
        try {
            callback.onInputQueueCreated(queue);
        } catch (RuntimeException | Error e) {
            queue.dispose();
            throw e;
        }
    }

    void dispose() {
        disposed = true;
        try {
            callback.onInputQueueDestroyed(queue);
        } finally {
            queue.dispose();
        }
    }

    // The caller recycles MotionEvent immediately. Retain an independent
    // Java copy for fall-through after the app calls AInputQueue_finishEvent.
    void send(InputEvent event, boolean generic) {
        InputEvent token = event instanceof MotionEvent
                ? MotionEvent.obtain((MotionEvent) event) : new KeyEvent((KeyEvent) event);
        queue.sendInputEvent(event, token, false, generic ? genericFinished : inputFinished);
    }

    private final InputQueue.FinishedInputEventCallback genericFinished =
            (token, handled) -> finish(token, handled, true);
    private final InputQueue.FinishedInputEventCallback inputFinished =
            (token, handled) -> finish(token, handled, false);

    private void finish(Object token, boolean handled, boolean generic) {
        if (token instanceof KeyEvent) {
            if (!disposed && !handled) root.dispatchKeyEvent((KeyEvent) token);
            return;
        }
        MotionEvent event = (MotionEvent) token;
        try {
            if (disposed || handled) return;
            if (generic) root.dispatchGenericMotionEvent(event);
            else root.dispatchTouchEvent(event);
        } finally {
            event.recycle();
        }
    }
}
